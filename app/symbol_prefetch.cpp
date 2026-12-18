#include "stdafx.h"

#include "symbol_prefetch.h"

#include "logger.h"
#include "portable_settings.h"
#include "storage_manager.h"

namespace {

constexpr DWORD kResolveTimeoutMs = 8000;
constexpr DWORD kConnectTimeoutMs = 8000;
constexpr DWORD kSendTimeoutMs = 15000;
constexpr DWORD kReceiveTimeoutMs = 20000;
constexpr int kPrefetchAttempts = 6;
constexpr DWORD kPrefetchRetryMs = 10000;

HANDLE g_stopEvent = nullptr;
HANDLE g_thread = nullptr;

std::wstring WindowsDirectory() {
    WCHAR path[MAX_PATH];
    UINT length = GetWindowsDirectoryW(path, ARRAYSIZE(path));
    if (length == 0 || length >= ARRAYSIZE(path)) {
        return {};
    }
    return path;
}

// Disk images store section data at PointerToRawData, while debug RVAs are
// relative to the mapped image. Convert before reading the CodeView record.
bool RvaToFileOffset(const BYTE* file,
                     size_t fileSize,
                     DWORD rva,
                     DWORD* offset) {
    if (fileSize < sizeof(IMAGE_DOS_HEADER)) {
        return false;
    }

    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0) {
        return false;
    }

    size_t ntOffset = static_cast<size_t>(dos->e_lfanew);
    if (ntOffset + sizeof(IMAGE_NT_HEADERS32) > fileSize) {
        return false;
    }

    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(file + ntOffset);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }

    WORD sectionCount = nt->FileHeader.NumberOfSections;
    size_t sectionOffset =
        ntOffset + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) +
        nt->FileHeader.SizeOfOptionalHeader;
    if (sectionOffset + sectionCount * sizeof(IMAGE_SECTION_HEADER) >
        fileSize) {
        return false;
    }

    auto* sections = reinterpret_cast<const IMAGE_SECTION_HEADER*>(
        file + sectionOffset);
    for (WORD i = 0; i < sectionCount; i++) {
        DWORD start = sections[i].VirtualAddress;
        DWORD size = sections[i].Misc.VirtualSize > sections[i].SizeOfRawData
                         ? sections[i].Misc.VirtualSize
                         : sections[i].SizeOfRawData;
        if (rva >= start && rva < start + size) {
            DWORD raw = sections[i].PointerToRawData + (rva - start);
            if (raw >= fileSize) {
                return false;
            }
            *offset = raw;
            return true;
        }
    }

    return false;
}

bool ReadPdbCacheKey(const std::wstring& path, std::wstring* cacheKey) {
    wil::unique_hfile file(CreateFileW(path.c_str(), GENERIC_READ,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE |
                                           FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) {
        return false;
    }

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.get(), &size) || size.QuadPart <= 0 ||
        size.QuadPart > 64 * 1024 * 1024) {
        return false;
    }

    std::vector<BYTE> bytes(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    if (!ReadFile(file.get(), bytes.data(), static_cast<DWORD>(bytes.size()),
                  &read, nullptr) ||
        read != bytes.size()) {
        return false;
    }

    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(bytes.data());
    if (bytes.size() < sizeof(IMAGE_DOS_HEADER) ||
        dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }

    size_t ntOffset = static_cast<size_t>(dos->e_lfanew);
    if (ntOffset + sizeof(IMAGE_NT_HEADERS32) > bytes.size()) {
        return false;
    }

    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(bytes.data() +
                                                           ntOffset);
    const IMAGE_DATA_DIRECTORY* debugDirectory = nullptr;
    if (nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        if (ntOffset + sizeof(IMAGE_NT_HEADERS64) > bytes.size()) {
            return false;
        }
        auto* nt64 = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
            bytes.data() + ntOffset);
        debugDirectory =
            &nt64->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    } else if (nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        debugDirectory =
            &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    } else {
        return false;
    }

    if (!debugDirectory->VirtualAddress ||
        debugDirectory->Size < sizeof(IMAGE_DEBUG_DIRECTORY)) {
        return false;
    }

    DWORD debugOffset = 0;
    if (!RvaToFileOffset(bytes.data(), bytes.size(),
                         debugDirectory->VirtualAddress, &debugOffset)) {
        return false;
    }

    DWORD entryCount = debugDirectory->Size / sizeof(IMAGE_DEBUG_DIRECTORY);
    for (DWORD i = 0; i < entryCount; i++) {
        size_t entryOffset =
            debugOffset + i * sizeof(IMAGE_DEBUG_DIRECTORY);
        if (entryOffset + sizeof(IMAGE_DEBUG_DIRECTORY) > bytes.size()) {
            return false;
        }

        auto* entry = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(
            bytes.data() + entryOffset);
        if (entry->Type != IMAGE_DEBUG_TYPE_CODEVIEW ||
            entry->SizeOfData < 24) {
            continue;
        }

        DWORD cvOffset = entry->PointerToRawData;
        if (cvOffset + 24 > bytes.size()) {
            continue;
        }

        const BYTE* cv = bytes.data() + cvOffset;
        if (memcmp(cv, "RSDS", 4) != 0) {
            continue;
        }

        GUID guid{};
        memcpy(&guid, cv + 4, sizeof(guid));
        DWORD age = 0;
        memcpy(&age, cv + 20, sizeof(age));

        WCHAR identifier[48];
        swprintf_s(identifier,
                   L"%08X%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X%x",
                   guid.Data1, guid.Data2, guid.Data3, guid.Data4[0],
                   guid.Data4[1], guid.Data4[2], guid.Data4[3], guid.Data4[4],
                   guid.Data4[5], guid.Data4[6], guid.Data4[7], age);
        *cacheKey = L"pdb_";
        *cacheKey += identifier;
        return true;
    }

    return false;
}

bool CacheAlreadyPresent(PCWSTR modName, const std::wstring& cacheKey) {
    try {
        if (StorageManager::GetInstance().IsPortable()) {
            auto path = StorageManager::GetInstance()
                            .GetModMetadataPath(L"mod-status")
                            .parent_path() /
                        (std::wstring(modName) + L".ini");
            IniFileSettings settings(path.c_str(), L"SymbolCache", false);
            auto value = settings.GetString(cacheKey.c_str());
            return value && !value->empty();
        }

        std::wstring subKey =
            L"SOFTWARE\\ShihabAlaq\\Engine\\ModsWritable\\";
        subKey += modName;
        subKey += L"\\SymbolCache";
        RegistrySettings settings(HKEY_LOCAL_MACHINE, subKey.c_str(), false);
        auto value = settings.GetString(cacheKey.c_str());
        return value && !value->empty();
    } catch (const std::exception&) {
        return false;
    }
}

bool StoreCache(PCWSTR modName,
                const std::wstring& cacheKey,
                const std::wstring& cacheValue) {
    try {
        if (StorageManager::GetInstance().IsPortable()) {
            auto path = StorageManager::GetInstance().GetModMetadataPath(
                            L"mod-status")
                            .parent_path() /
                        (std::wstring(modName) + L".ini");
            IniFileSettings settings(path.c_str(), L"SymbolCache", true);
            settings.SetString(cacheKey.c_str(), cacheValue.c_str());
            return true;
        }

        std::wstring subKey =
            L"SOFTWARE\\ShihabAlaq\\Engine\\ModsWritable\\";
        subKey += modName;
        subKey += L"\\SymbolCache";
        RegistrySettings settings(HKEY_LOCAL_MACHINE, subKey.c_str(), true);
        settings.SetString(cacheKey.c_str(), cacheValue.c_str());
        return true;
    } catch (const std::exception& e) {
        LOG(L"Symbol prefetch: couldn't store cache for %s: %S", modName,
            e.what());
        return false;
    }
}

bool DownloadText(const std::wstring& url, std::wstring* text, DWORD* status) {
    *status = 0;
    text->clear();

    URL_COMPONENTS parts{sizeof(parts)};
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts)) {
        return false;
    }

    HINTERNET session =
        WinHttpOpen(L"ShihabAlaq-symbol-prefetch",
                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        return false;
    }

    WinHttpSetTimeouts(session, kResolveTimeoutMs, kConnectTimeoutMs,
                       kSendTimeoutMs, kReceiveTimeoutMs);

    std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    HINTERNET connect = WinHttpConnect(session, host.c_str(), parts.nPort, 0);
    if (!connect) {
        WinHttpCloseHandle(session);
        return false;
    }

    std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
    HINTERNET request = WinHttpOpenRequest(
        connect, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!request) {
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        return false;
    }

    bool ok = WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                 WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(request, nullptr);
    if (ok) {
        DWORD statusSize = sizeof(*status);
        WinHttpQueryHeaders(request,
                            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, status, &statusSize,
                            WINHTTP_NO_HEADER_INDEX);

        std::string body;
        while (ok) {
            DWORD available = 0;
            if (!WinHttpQueryDataAvailable(request, &available)) {
                ok = false;
                break;
            }
            if (available == 0) {
                break;
            }
            if (body.size() + available > 1024 * 1024) {
                ok = false;
                break;
            }

            size_t offset = body.size();
            body.resize(offset + available);
            DWORD downloaded = 0;
            if (!WinHttpReadData(request, body.data() + offset, available,
                                 &downloaded)) {
                ok = false;
                break;
            }
            body.resize(offset + downloaded);
        }

        if (ok && *status == 200) {
            int wideLength = MultiByteToWideChar(
                CP_UTF8, 0, body.data(), static_cast<int>(body.size()), nullptr,
                0);
            if (wideLength <= 0) {
                ok = false;
            } else {
                text->assign(wideLength, L'\0');
                MultiByteToWideChar(CP_UTF8, 0, body.data(),
                                    static_cast<int>(body.size()), text->data(),
                                    wideLength);
            }
        }
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return ok;
}

void PrefetchOnce(bool* transportFailed) {
    *transportFailed = false;

    std::wstring windows = WindowsDirectory();
    if (windows.empty()) {
        return;
    }

    const std::wstring modules[] = {
        windows + L"\\System32\\shell32.dll",
        windows + L"\\explorer.exe",
        windows + L"\\System32\\Windows.Storage.dll",
        windows + L"\\System32\\ExplorerFrame.dll",
        windows + L"\\System32\\twinui.pcshell.dll",
    };

    std::vector<std::wstring> cacheKeys;
    for (const auto& module : modules) {
        std::wstring cacheKey;
        if (ReadPdbCacheKey(module, &cacheKey)) {
            cacheKeys.push_back(std::move(cacheKey));
        }
    }

    if (cacheKeys.empty()) {
        return;
    }

    StorageManager::GetInstance().EnumEngineMods([&](PCWSTR modName) {
        if (WaitForSingleObject(g_stopEvent, 0) == WAIT_OBJECT_0) {
            return;
        }

        if (!modName || wcsncmp(modName, L"local@", 6) == 0) {
            return;
        }

        try {
            auto config =
                StorageManager::GetInstance().GetEngineModConfig(modName,
                                                                 false);
            if (config->GetInt(L"Disabled").value_or(0)) {
                return;
            }
        } catch (const std::exception&) {
            return;
        }

        for (const auto& cacheKey : cacheKeys) {
            if (WaitForSingleObject(g_stopEvent, 0) == WAIT_OBJECT_0) {
                return;
            }

            if (CacheAlreadyPresent(modName, cacheKey)) {
                continue;
            }

            std::wstring url =
                L"https://ramensoftware.github.io/windhawk-mod-symbol-cache/";
            url += modName;
            url += L'/';
            url += cacheKey;
            url += L".txt";

            std::wstring cacheValue;
            DWORD status = 0;
            if (!DownloadText(url, &cacheValue, &status)) {
                *transportFailed = true;
                continue;
            }
            if (status == 200 && !cacheValue.empty()) {
                if (StoreCache(modName, cacheKey, cacheValue)) {
                    VERBOSE(L"Symbol prefetch: stored %s for %s",
                            cacheKey.c_str(), modName);
                }
            }
        }
    });
}

DWORD WINAPI PrefetchThread(LPVOID) {
    for (int attempt = 0; attempt < kPrefetchAttempts; attempt++) {
        if (WaitForSingleObject(g_stopEvent, 0) == WAIT_OBJECT_0) {
            break;
        }

        bool transportFailed = false;
        try {
            PrefetchOnce(&transportFailed);
        } catch (const std::exception& e) {
            LOG(L"Symbol prefetch failed: %S", e.what());
            transportFailed = true;
        }

        if (!transportFailed) {
            break;
        }

        if (WaitForSingleObject(g_stopEvent, kPrefetchRetryMs) ==
            WAIT_OBJECT_0) {
            break;
        }
    }

    return 0;
}

}  // namespace

namespace SymbolPrefetch {

void Start() {
    if (g_thread) {
        return;
    }

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_stopEvent) {
        LOG(L"Symbol prefetch: CreateEvent failed %u", GetLastError());
        return;
    }

    g_thread = CreateThread(nullptr, 0, PrefetchThread, nullptr, 0, nullptr);
    if (!g_thread) {
        LOG(L"Symbol prefetch: CreateThread failed %u", GetLastError());
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
    }
}

void Stop() {
    if (g_stopEvent) {
        SetEvent(g_stopEvent);
    }

    if (g_thread) {
        WaitForSingleObject(g_thread, 20000);
        CloseHandle(g_thread);
        g_thread = nullptr;
    }

    if (g_stopEvent) {
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
    }
}

}  // namespace SymbolPrefetch
