#pragma once

// Shihab Alaq: the crash guard. Runs in the service, which may write the mods'
// configuration. Every program crash Windows logs (Application Error, event
// 1000) is checked as it is logged: when the faulting module is a mod's DLL,
// that mod is turned off at once. The subscription resumes after the last
// crash it handled, so crashes logged while the engine wasn't running, such as
// just before a shutdown, are handled on the next start, before any mod loads.
// An Explorer crash in a Windows module is matched against a dump's stacks
// when one can be read. Repeated Explorer crashes turn every mod off.
class ModCrashGuard {
   public:
    ModCrashGuard();

    // Signaled when new crash events are available; manual reset, drained by
    // HandleNewEvents.
    HANDLE GetEventHandle() const;
    void HandleNewEvents();

    // Turns every mod which is on off, recording why ("crash", "trace",
    // "explorer" or "user"), and tells the tray icon. Returns how many were
    // turned off.
    static int DisableAllMods(PCWSTR reason);

   private:
    struct Crash {
        std::wstring program;
        std::wstring programPath;
        std::wstring faultingModule;
        DWORD exceptionCode = 0;
        DWORD processId = 0;
        ULONGLONG time = 0;  // FILETIME, UTC
    };

    std::optional<Crash> ReadCrash(EVT_HANDLE eventHandle);
    void HandleCrash(const Crash& crash);
    void HandleExplorerCrash(const Crash& crash);
    void LoadExplorerCrashTimes();
    void SaveExplorerCrashTimes();
    std::wstring ModNameForLibrary(PCWSTR libraryFileName) const;

    // Explorer crashes this many times within either period below, outside a
    // named mod, and all mods are turned off.
    constexpr static size_t kExplorerCrashLimit = 3;
    constexpr static ULONGLONG kExplorerCrashBurst =
        2ULL * 60 * 10000000;  // 2 minutes, in FILETIME units
    constexpr static ULONGLONG kExplorerCrashPeriod =
        24ULL * 60 * 60 * 10000000;  // 24 hours

    wil::unique_event m_event;
    wil::unique_evt_handle m_subscription;
    std::wstring m_explorerPath;
    std::vector<ULONGLONG> m_explorerCrashTimes;
};
