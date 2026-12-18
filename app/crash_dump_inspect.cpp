#include "stdafx.h"

#include "crash_dump_inspect.h"

#include "logger.h"

#include <algorithm>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace {

constexpr DWORD kMinidumpSignature = 0x504D444D;  // MDMP
constexpr DWORD kThreadListStream = 3;
constexpr DWORD kModuleListStream = 4;
constexpr DWORD kMemoryListStream = 5;
constexpr DWORD kExceptionStream = 6;
constexpr DWORD kSystemInfoStream = 7;
constexpr DWORD kMemory64ListStream = 9;
constexpr USHORT kProcessorAmd64 = 9;
constexpr size_t kMaxDumpBytes = 512ull * 1024 * 1024;
constexpr int kDumpWaitAttempts = 16;
constexpr DWORD kDumpWaitMs = 500;
constexpr ULONGLONG kDumpTimeSlack = 5ULL * 60 * 10000000;  // 5 minutes

#pragma pack(push, 4)
struct MinidumpHeader {
    DWORD signature;
    DWORD version;
    DWORD streamCount;
    DWORD streamDirectoryRva;
    DWORD checksum;
    DWORD timeDateStamp;
    ULONGLONG flags;
};
struct MinidumpDirectory {
    DWORD streamType;
    DWORD dataSize;
    DWORD rva;
};
#pragma pack(pop)

struct MappedFile {
    wil::unique_handle file;
    wil::unique_handle mapping;
    wil::unique_mapview_ptr<BYTE> view;
    size_t size = 0;

    const BYTE* data() const { return view.get(); }
};

bool MapExistingFile(PCWSTR path, MappedFile* mapped) {
    mapped->file.reset(CreateFile(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!mapped->file) {
        return false;
    }

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(mapped->file.get(), &size) || size.QuadPart < 32 ||
        static_cast<ULONGLONG>(size.QuadPart) > kMaxDumpBytes) {
        return false;
    }

    mapped->mapping.reset(CreateFileMapping(mapped->file.get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
    if (!mapped->mapping) {
        return false;
    }

    mapped->view.reset(static_cast<BYTE*>(MapViewOfFile(mapped->mapping.get(), FILE_MAP_READ, 0, 0, 0)));
    if (!mapped->view) {
        return false;
    }

    mapped->size = static_cast<size_t>(size.QuadPart);
    return true;
}

bool InRange(size_t size, DWORD rva, size_t bytes) {
    return rva <= size && bytes <= size - rva;
}

std::wstring ReadDumpString(const BYTE* data, size_t size, DWORD rva) {
    if (!InRange(size, rva, sizeof(DWORD))) {
        return {};
    }

    DWORD bytes = *reinterpret_cast<const DWORD*>(data + rva);
    if (bytes > 520 || !InRange(size, rva + sizeof(DWORD), bytes)) {
        return {};
    }

    return std::wstring(reinterpret_cast<const WCHAR*>(data + rva + sizeof(DWORD)), bytes / sizeof(WCHAR));
}

std::wstring FileNameOf(std::wstring_view path) {
    size_t slash = path.find_last_of(L"\\/");
    return std::wstring(slash == std::wstring_view::npos ? path : path.substr(slash + 1));
}

bool EqualsFileName(std::wstring_view path, PCWSTR fileName) {
    return _wcsicmp(FileNameOf(path).c_str(), fileName) == 0;
}

bool IsModPath(std::wstring_view path) {
    std::wstring lower(path);
    CharLowerBuff(lower.data(), static_cast<DWORD>(lower.size()));
    return lower.find(L"\\engine\\mods\\") != std::wstring::npos;
}

bool IsUbiquitousFaultModule(PCWSTR faultingModule) {
    return _wcsicmp(faultingModule, L"ntdll.dll") == 0 ||
           _wcsicmp(faultingModule, L"kernelbase.dll") == 0 ||
           _wcsicmp(faultingModule, L"kernel32.dll") == 0 ||
           _wcsicmp(faultingModule, L"win32u.dll") == 0;
}

struct DumpModule {
    ULONGLONG base = 0;
    DWORD size = 0;
    std::wstring path;
};

struct DumpRange {
    ULONGLONG start = 0;
    ULONGLONG size = 0;
    DWORD rva = 0;
};

class DumpView {
   public:
    bool Open(PCWSTR path) {
        if (!MapExistingFile(path, &m_file)) {
            return false;
        }

        const BYTE* data = m_file.data();
        if (m_file.size < sizeof(MinidumpHeader)) {
            return false;
        }

        auto* header = reinterpret_cast<const MinidumpHeader*>(data);
        if (header->signature != kMinidumpSignature || header->streamCount > 256) {
            return false;
        }

        if (!InRange(m_file.size, header->streamDirectoryRva,
                     header->streamCount * sizeof(MinidumpDirectory))) {
            return false;
        }

        auto* dir = reinterpret_cast<const MinidumpDirectory*>(data + header->streamDirectoryRva);
        for (DWORD i = 0; i < header->streamCount; i++) {
            m_streams[dir[i].streamType] = dir[i];
        }

        return ReadModules() && ReadMemory();
    }

    DWORD CrashThreadId() const {
        auto it = m_streams.find(kExceptionStream);
        if (it == m_streams.end() || it->second.dataSize < sizeof(DWORD) ||
            !InRange(m_file.size, it->second.rva, sizeof(DWORD))) {
            return 0;
        }
        return *reinterpret_cast<const DWORD*>(m_file.data() + it->second.rva);
    }

    USHORT ProcessorArchitecture() const {
        auto it = m_streams.find(kSystemInfoStream);
        if (it == m_streams.end() || it->second.dataSize < sizeof(USHORT) ||
            !InRange(m_file.size, it->second.rva, sizeof(USHORT))) {
            return 0xFFFF;
        }
        return *reinterpret_cast<const USHORT*>(m_file.data() + it->second.rva);
    }

    const std::vector<DumpModule>& Modules() const { return m_modules; }

    const DumpModule* ModuleFor(ULONGLONG address) const {
        for (const auto& module : m_modules) {
            if (address >= module.base && address < module.base + module.size) {
                return &module;
            }
        }
        return nullptr;
    }

    bool ReadBytes(ULONGLONG address, void* buffer, size_t bytes) const {
        for (const auto& range : m_ranges) {
            if (address >= range.start && address + bytes <= range.start + range.size) {
                DWORD offset = range.rva + static_cast<DWORD>(address - range.start);
                if (!InRange(m_file.size, offset, bytes)) {
                    return false;
                }
                memcpy(buffer, m_file.data() + offset, bytes);
                return true;
            }
        }
        return false;
    }

    std::optional<ULONGLONG> ReadU64(ULONGLONG address) const {
        ULONGLONG value = 0;
        if (!ReadBytes(address, &value, sizeof(value))) {
            return std::nullopt;
        }
        return value;
    }

    bool ReadThreadContext(DWORD threadId, ULONGLONG* rip, ULONGLONG* rsp, ULONGLONG* rbp) const {
        auto it = m_streams.find(kThreadListStream);
        if (it == m_streams.end() || it->second.dataSize < sizeof(DWORD)) {
            return false;
        }

        const BYTE* blob = m_file.data() + it->second.rva;
        if (!InRange(m_file.size, it->second.rva, it->second.dataSize)) {
            return false;
        }

        DWORD count = *reinterpret_cast<const DWORD*>(blob);
        if (count > 4096 || sizeof(DWORD) + count * 48 > it->second.dataSize) {
            return false;
        }

        for (DWORD i = 0; i < count; i++) {
            const BYTE* thread = blob + sizeof(DWORD) + i * 48;
            if (*reinterpret_cast<const DWORD*>(thread) != threadId) {
                continue;
            }

            DWORD ctxSize = *reinterpret_cast<const DWORD*>(thread + 40);
            DWORD ctxRva = *reinterpret_cast<const DWORD*>(thread + 44);
            if (ctxSize < 0x100 || !InRange(m_file.size, ctxRva, ctxSize)) {
                return false;
            }

            const BYTE* ctx = m_file.data() + ctxRva;
            *rsp = *reinterpret_cast<const ULONGLONG*>(ctx + 0x98);
            *rbp = *reinterpret_cast<const ULONGLONG*>(ctx + 0xA0);
            *rip = *reinterpret_cast<const ULONGLONG*>(ctx + 0xF8);
            return true;
        }

        return false;
    }

    std::vector<DWORD> ThreadIds() const {
        std::vector<DWORD> ids;
        auto it = m_streams.find(kThreadListStream);
        if (it == m_streams.end() || it->second.dataSize < sizeof(DWORD) ||
            !InRange(m_file.size, it->second.rva, it->second.dataSize)) {
            return ids;
        }

        const BYTE* blob = m_file.data() + it->second.rva;
        DWORD count = *reinterpret_cast<const DWORD*>(blob);
        if (count > 4096 || sizeof(DWORD) + count * 48 > it->second.dataSize) {
            return ids;
        }

        ids.reserve(count);
        for (DWORD i = 0; i < count; i++) {
            ids.push_back(*reinterpret_cast<const DWORD*>(blob + sizeof(DWORD) + i * 48));
        }
        return ids;
    }

   private:
    bool ReadModules() {
        auto it = m_streams.find(kModuleListStream);
        if (it == m_streams.end() || it->second.dataSize < sizeof(DWORD) ||
            !InRange(m_file.size, it->second.rva, it->second.dataSize)) {
            return false;
        }

        const BYTE* blob = m_file.data() + it->second.rva;
        DWORD count = *reinterpret_cast<const DWORD*>(blob);
        if (count > 4096 || sizeof(DWORD) + count * 108 > it->second.dataSize) {
            return false;
        }

        m_modules.reserve(count);
        for (DWORD i = 0; i < count; i++) {
            const BYTE* module = blob + sizeof(DWORD) + i * 108;
            DumpModule item;
            item.base = *reinterpret_cast<const ULONGLONG*>(module);
            item.size = *reinterpret_cast<const DWORD*>(module + 8);
            DWORD nameRva = *reinterpret_cast<const DWORD*>(module + 20);
            item.path = ReadDumpString(m_file.data(), m_file.size, nameRva);
            m_modules.push_back(std::move(item));
        }
        return true;
    }

    bool ReadMemory() {
        if (auto it = m_streams.find(kMemoryListStream);
            it != m_streams.end() && it->second.dataSize >= sizeof(DWORD) &&
            InRange(m_file.size, it->second.rva, it->second.dataSize)) {
            const BYTE* blob = m_file.data() + it->second.rva;
            DWORD count = *reinterpret_cast<const DWORD*>(blob);
            if (count < 100000 && sizeof(DWORD) + count * 16 <= it->second.dataSize) {
                for (DWORD i = 0; i < count; i++) {
                    const BYTE* range = blob + sizeof(DWORD) + i * 16;
                    m_ranges.push_back({*reinterpret_cast<const ULONGLONG*>(range),
                                        *reinterpret_cast<const DWORD*>(range + 8),
                                        *reinterpret_cast<const DWORD*>(range + 12)});
                }
            }
        }

        if (auto it = m_streams.find(kMemory64ListStream);
            it != m_streams.end() && it->second.dataSize >= 16 &&
            InRange(m_file.size, it->second.rva, it->second.dataSize)) {
            const BYTE* blob = m_file.data() + it->second.rva;
            ULONGLONG count = *reinterpret_cast<const ULONGLONG*>(blob);
            ULONGLONG rva = *reinterpret_cast<const ULONGLONG*>(blob + 8);
            if (count < 1000000 && 16 + count * 16 <= it->second.dataSize) {
                for (ULONGLONG i = 0; i < count; i++) {
                    const BYTE* range = blob + 16 + i * 16;
                    ULONGLONG start = *reinterpret_cast<const ULONGLONG*>(range);
                    ULONGLONG size = *reinterpret_cast<const ULONGLONG*>(range + 8);
                    if (rva <= MAXDWORD) {
                        m_ranges.push_back({start, size, static_cast<DWORD>(rva)});
                    }
                    rva += size;
                }
            }
        }

        return true;
    }

    MappedFile m_file;
    std::unordered_map<DWORD, MinidumpDirectory> m_streams;
    std::vector<DumpModule> m_modules;
    std::vector<DumpRange> m_ranges;
};

class PeImage {
   public:
    bool Load(PCWSTR path) {
        if (!MapExistingFile(path, &m_file) || m_file.size < sizeof(IMAGE_DOS_HEADER)) {
            return false;
        }

        const BYTE* data = m_file.data();
        auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(data);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 ||
            !InRange(m_file.size, static_cast<DWORD>(dos->e_lfanew), sizeof(IMAGE_NT_HEADERS64))) {
            return false;
        }

        auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(data + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE ||
            nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
            nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) {
            return false;
        }

        DWORD sectionsOffset = static_cast<DWORD>(dos->e_lfanew) + sizeof(DWORD) +
                               sizeof(IMAGE_FILE_HEADER) + nt->FileHeader.SizeOfOptionalHeader;
        if (!InRange(m_file.size, sectionsOffset,
                     nt->FileHeader.NumberOfSections * sizeof(IMAGE_SECTION_HEADER))) {
            return false;
        }

        auto* sections = reinterpret_cast<const IMAGE_SECTION_HEADER*>(data + sectionsOffset);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++) {
            DWORD span = std::max(sections[i].Misc.VirtualSize, sections[i].SizeOfRawData);
            m_sections.push_back({sections[i].VirtualAddress, span, sections[i].PointerToRawData});
        }

        const auto& except = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        DWORD table = RvaToOffset(except.VirtualAddress);
        if (except.Size >= 12 && table != MAXDWORD) {
            DWORD count = except.Size / 12;
            for (DWORD i = 0; i < count; i++) {
                DWORD offset = table + i * 12;
                if (!InRange(m_file.size, offset, 12)) {
                    break;
                }
                m_functions.push_back({*reinterpret_cast<const DWORD*>(data + offset),
                                       *reinterpret_cast<const DWORD*>(data + offset + 4),
                                       *reinterpret_cast<const DWORD*>(data + offset + 8)});
            }
        }

        return true;
    }

    std::optional<std::tuple<DWORD, DWORD, DWORD>> FindFunction(DWORD rva) const {
        int lo = 0;
        int hi = static_cast<int>(m_functions.size()) - 1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            const auto& fn = m_functions[mid];
            if (rva < std::get<0>(fn)) {
                hi = mid - 1;
            } else if (rva >= std::get<1>(fn)) {
                lo = mid + 1;
            } else {
                return fn;
            }
        }
        return std::nullopt;
    }

    const BYTE* Rva(DWORD rva, size_t bytes) const {
        DWORD offset = RvaToOffset(rva);
        if (offset == MAXDWORD || !InRange(m_file.size, offset, bytes)) {
            return nullptr;
        }
        return m_file.data() + offset;
    }

   private:
    DWORD RvaToOffset(DWORD rva) const {
        for (const auto& section : m_sections) {
            if (rva >= std::get<0>(section) && rva < std::get<0>(section) + std::get<1>(section)) {
                DWORD offset = std::get<2>(section) + (rva - std::get<0>(section));
                return offset < m_file.size ? offset : MAXDWORD;
            }
        }
        return MAXDWORD;
    }

    MappedFile m_file;
    std::vector<std::tuple<DWORD, DWORD, DWORD>> m_sections;  // va, span, raw
    std::vector<std::tuple<DWORD, DWORD, DWORD>> m_functions;
};

std::unordered_map<std::wstring, std::optional<PeImage>> g_peCache;

const PeImage* GetPe(const std::wstring& path) {
    auto it = g_peCache.find(path);
    if (it == g_peCache.end()) {
        PeImage image;
        if (image.Load(path.c_str())) {
            it = g_peCache.emplace(path, std::move(image)).first;
        } else {
            it = g_peCache.emplace(path, std::nullopt).first;
        }
    }
    return it->second ? &*it->second : nullptr;
}

bool LeafReturn(const DumpView& dump, ULONGLONG* rip, ULONGLONG* rsp) {
    auto ret = dump.ReadU64(*rsp);
    if (!ret || *ret == 0) {
        return false;
    }
    *rip = *ret;
    *rsp += 8;
    return true;
}

bool UnwindOnce(const DumpView& dump, ULONGLONG* rip, ULONGLONG* rsp, ULONGLONG* rbp) {
    const DumpModule* module = dump.ModuleFor(*rip);
    if (!module) {
        return LeafReturn(dump, rip, rsp);
    }

    const PeImage* pe = GetPe(module->path);
    if (!pe) {
        return LeafReturn(dump, rip, rsp);
    }

    DWORD rva = static_cast<DWORD>(*rip - module->base);
    auto function = pe->FindFunction(rva);
    if (!function) {
        return LeafReturn(dump, rip, rsp);
    }

    DWORD begin = std::get<0>(*function);
    DWORD unwindRva = std::get<2>(*function);

    for (int chain = 0; chain < 8; chain++) {
        const BYTE* unwind = pe->Rva(unwindRva, 4);
        if (!unwind) {
            return false;
        }

        BYTE flags = unwind[0] >> 3;
        BYTE prolog = unwind[1];
        BYTE count = unwind[2];
        BYTE frameReg = unwind[3] & 0xF;
        BYTE frameOff = unwind[3] >> 4;
        const BYTE* codes = pe->Rva(unwindRva + 4, count * 2u);
        if (count && !codes) {
            return false;
        }

        DWORD offsetInFn = rva - begin;
        bool inProlog = offsetInFn < prolog;
        ULONGLONG current = *rsp;
        BYTE slot = 0;
        while (slot < count) {
            BYTE codeOff = codes[slot * 2];
            BYTE opInfo = codes[slot * 2 + 1];
            BYTE op = opInfo & 0xF;
            BYTE info = opInfo >> 4;
            slot++;
            bool apply = !inProlog || offsetInFn >= codeOff;

            switch (op) {
                case 0:  // PUSH_NONVOL
                    if (apply) {
                        if (info == 5) {
                            auto saved = dump.ReadU64(current);
                            if (!saved) {
                                return false;
                            }
                            *rbp = *saved;
                        }
                        current += 8;
                    }
                    break;
                case 1:  // ALLOC_LARGE
                    if (info == 0) {
                        if (slot >= count) {
                            return false;
                        }
                        USHORT size = *reinterpret_cast<const USHORT*>(codes + slot * 2);
                        slot++;
                        if (apply) {
                            current += static_cast<ULONGLONG>(size) * 8;
                        }
                    } else {
                        if (slot + 1 >= count) {
                            return false;
                        }
                        DWORD size = *reinterpret_cast<const DWORD*>(codes + slot * 2);
                        slot = static_cast<BYTE>(slot + 2);
                        if (apply) {
                            current += size;
                        }
                    }
                    break;
                case 2:  // ALLOC_SMALL
                    if (apply) {
                        current += static_cast<ULONGLONG>(info + 1) * 8;
                    }
                    break;
                case 3:  // SET_FPREG
                    if (apply) {
                        ULONGLONG frame = frameReg == 5 ? *rbp : current;
                        current = frame - static_cast<ULONGLONG>(frameOff) * 16;
                    }
                    break;
                case 4:
                    slot++;
                    break;
                case 5:
                    slot = static_cast<BYTE>(slot + 2);
                    break;
                case 8:
                    slot++;
                    break;
                case 9:
                    slot = static_cast<BYTE>(slot + 2);
                    break;
                case 10:  // PUSH_MACHFRAME
                    if (info == 1 && apply) {
                        current += 8;
                    }
                    if (apply) {
                        auto newRip = dump.ReadU64(current);
                        auto newRsp = dump.ReadU64(current + 24);
                        if (!newRip || !newRsp || *newRip == 0) {
                            return false;
                        }
                        *rip = *newRip;
                        *rsp = *newRsp;
                        return true;
                    }
                    break;
                default:
                    return false;
            }

            if (slot > count) {
                return false;
            }
        }

        if (flags & 0x4) {  // UNW_FLAG_CHAININFO
            BYTE aligned = static_cast<BYTE>((count + 1) & ~1);
            const BYTE* chained = pe->Rva(unwindRva + 4 + aligned * 2, 12);
            if (!chained) {
                return false;
            }
            begin = *reinterpret_cast<const DWORD*>(chained);
            unwindRva = *reinterpret_cast<const DWORD*>(chained + 8);
            rva = begin;
            *rsp = current;
            continue;
        }

        auto ret = dump.ReadU64(current);
        if (!ret || *ret == 0) {
            return false;
        }
        *rip = *ret;
        *rsp = current + 8;
        return true;
    }

    return false;
}

std::vector<std::wstring> WalkThreadModules(const DumpView& dump, DWORD threadId) {
    std::vector<std::wstring> files;
    ULONGLONG rip = 0, rsp = 0, rbp = 0;
    if (!dump.ReadThreadContext(threadId, &rip, &rsp, &rbp)) {
        return files;
    }

    std::unordered_set<ULONGLONG> seen;
    for (int i = 0; i < 64; i++) {
        if (!seen.insert(rip ^ (rsp << 1)).second) {
            break;
        }

        if (const DumpModule* module = dump.ModuleFor(rip)) {
            files.push_back(FileNameOf(module->path));
        }

        ULONGLONG prevRip = rip;
        ULONGLONG prevRsp = rsp;
        if (!UnwindOnce(dump, &rip, &rsp, &rbp) || (rip == prevRip && rsp == prevRsp) ||
            rsp < prevRsp) {
            break;
        }
    }
    return files;
}

bool StackHasFile(const std::vector<std::wstring>& stack, PCWSTR fileName) {
    return std::any_of(stack.begin(), stack.end(),
                       [&](const std::wstring& file) { return _wcsicmp(file.c_str(), fileName) == 0; });
}

void AddUnique(std::vector<std::wstring>* list, const std::wstring& value) {
    if (std::none_of(list->begin(), list->end(),
                     [&](const std::wstring& item) { return _wcsicmp(item.c_str(), value.c_str()) == 0; })) {
        list->push_back(value);
    }
}

std::optional<std::wstring> FindDumpInFolder(const std::wstring& folder,
                                             DWORD processId,
                                             ULONGLONG crashTime) {
    WCHAR name[64];
    swprintf_s(name, L"explorer.exe.%u.dmp", processId);
    std::wstring path = folder + L"\\" + name;
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesEx(path.c_str(), GetFileExInfoStandard, &info)) {
        return std::nullopt;
    }

    ULONGLONG written = (static_cast<ULONGLONG>(info.ftLastWriteTime.dwHighDateTime) << 32) |
                        info.ftLastWriteTime.dwLowDateTime;
    ULONGLONG delta = written > crashTime ? written - crashTime : crashTime - written;
    if (crashTime && delta > kDumpTimeSlack) {
        return std::nullopt;
    }
    return path;
}

void CollectProfileDumpFolders(std::vector<std::wstring>* folders) {
    wil::unique_hkey key;
    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE,
                     L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\ProfileList", 0,
                     KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return;
    }

    for (DWORD index = 0;; index++) {
        WCHAR sid[256];
        DWORD sidLen = ARRAYSIZE(sid);
        LSTATUS error = RegEnumKeyEx(key.get(), index, sid, &sidLen, nullptr, nullptr, nullptr, nullptr);
        if (error == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (error != ERROR_SUCCESS) {
            break;
        }

        wil::unique_hkey profile;
        if (RegOpenKeyEx(key.get(), sid, 0, KEY_READ | KEY_WOW64_64KEY, &profile) != ERROR_SUCCESS) {
            continue;
        }

        WCHAR path[MAX_PATH];
        DWORD pathBytes = sizeof(path);
        DWORD type = 0;
        if (RegQueryValueEx(profile.get(), L"ProfileImagePath", nullptr, &type,
                            reinterpret_cast<BYTE*>(path), &pathBytes) != ERROR_SUCCESS ||
            (type != REG_SZ && type != REG_EXPAND_SZ)) {
            continue;
        }

        WCHAR expanded[MAX_PATH];
        PCWSTR profilePath = path;
        if (type == REG_EXPAND_SZ) {
            if (!ExpandEnvironmentStrings(path, expanded, ARRAYSIZE(expanded))) {
                continue;
            }
            profilePath = expanded;
        }

        folders->push_back(std::wstring(profilePath) + L"\\AppData\\Local\\CrashDumps");
    }
}

void CollectWerDumps(DWORD processId, ULONGLONG crashTime, std::vector<std::wstring>* dumps) {
    WCHAR programData[MAX_PATH];
    DWORD n = GetEnvironmentVariable(L"ProgramData", programData, ARRAYSIZE(programData));
    if (!n || n >= ARRAYSIZE(programData)) {
        return;
    }

    const WCHAR* roots[] = {L"\\Microsoft\\Windows\\WER\\ReportArchive",
                            L"\\Microsoft\\Windows\\WER\\ReportQueue"};
    for (PCWSTR root : roots) {
        std::wstring folder = std::wstring(programData) + root;
        WIN32_FIND_DATA find{};
        wil::unique_hfind handle(FindFirstFile((folder + L"\\AppCrash_Explorer*").c_str(), &find));
        if (!handle) {
            handle.reset(FindFirstFile((folder + L"\\AppCrash_explorer*").c_str(), &find));
        }
        if (!handle) {
            continue;
        }

        do {
            if (!(find.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                continue;
            }

            ULONGLONG written = (static_cast<ULONGLONG>(find.ftLastWriteTime.dwHighDateTime) << 32) |
                                find.ftLastWriteTime.dwLowDateTime;
            ULONGLONG delta = written > crashTime ? written - crashTime : crashTime - written;
            if (crashTime && delta > kDumpTimeSlack) {
                continue;
            }

            std::wstring report = folder + L"\\" + find.cFileName;
            WIN32_FIND_DATA dumpFind{};
            wil::unique_hfind dumpHandle(FindFirstFile((report + L"\\*.dmp").c_str(), &dumpFind));
            if (!dumpHandle) {
                continue;
            }
            do {
                dumps->push_back(report + L"\\" + dumpFind.cFileName);
            } while (FindNextFile(dumpHandle.get(), &dumpFind));
        } while (FindNextFile(handle.get(), &find));
    }

    UNREFERENCED_PARAMETER(processId);
}

std::optional<std::wstring> FindExplorerDump(DWORD processId, ULONGLONG crashTime) {
    std::vector<std::wstring> folders;
    CollectProfileDumpFolders(&folders);
    for (const auto& folder : folders) {
        if (auto path = FindDumpInFolder(folder, processId, crashTime)) {
            return path;
        }
    }

    std::vector<std::wstring> werDumps;
    CollectWerDumps(processId, crashTime, &werDumps);
    if (!werDumps.empty()) {
        return werDumps.front();
    }
    return std::nullopt;
}

CrashDumpInspect InspectDumpFile(PCWSTR path, PCWSTR faultingModule) {
    CrashDumpInspect result;
    DumpView dump;
    if (!dump.Open(path)) {
        LOG(L"Crash guard: dump unreadable %s", path);
        return result;
    }

    result.dumpFound = true;
    for (const auto& module : dump.Modules()) {
        if (IsModPath(module.path)) {
            AddUnique(&result.loadedModFiles, FileNameOf(module.path));
        }
    }

    if (dump.ProcessorArchitecture() != kProcessorAmd64) {
        LOG(L"Crash guard: dump is not AMD64, stacks not walked");
        return result;
    }

    DWORD crashTid = dump.CrashThreadId();
    auto crashStack = WalkThreadModules(dump, crashTid);
    bool ubiquitous = IsUbiquitousFaultModule(faultingModule);

    auto consider = [&](const std::vector<std::wstring>& stack, bool crashThread) {
        bool faultOnStack = StackHasFile(stack, faultingModule);
        for (const auto& loaded : result.loadedModFiles) {
            if (!StackHasFile(stack, loaded.c_str())) {
                continue;
            }
            // Crash thread: any mod frame is a trace. Other threads: the mod
            // must share the stack with the faulting module, and that module
            // must not be one every thread returns through.
            if (crashThread || (!ubiquitous && faultOnStack)) {
                AddUnique(&result.implicatedModFiles, loaded);
            }
        }
    };

    consider(crashStack, true);
    for (DWORD threadId : dump.ThreadIds()) {
        if (threadId == crashTid) {
            continue;
        }
        consider(WalkThreadModules(dump, threadId), false);
    }

    LOG(L"Crash guard: dump %s loaded mods %zu implicated %zu", path,
        result.loadedModFiles.size(), result.implicatedModFiles.size());
    return result;
}

}  // namespace

CrashDumpInspect InspectExplorerCrashDump(DWORD processId,
                                          ULONGLONG crashTime,
                                          PCWSTR faultingModule,
                                          bool waitForDump) {
    g_peCache.clear();

    int attempts = waitForDump ? kDumpWaitAttempts : 1;
    for (int i = 0; i < attempts; i++) {
        if (auto path = FindExplorerDump(processId, crashTime)) {
            auto result = InspectDumpFile(path->c_str(), faultingModule);
            if (result.dumpFound) {
                return result;
            }
        }
        if (i + 1 < attempts) {
            Sleep(kDumpWaitMs);
        }
    }

    LOG(L"Crash guard: no explorer dump for pid %u", processId);
    return {};
}
