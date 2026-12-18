#pragma once

// Shihab Alaq: read an Explorer crash dump from disk. The service does not
// attach to the dead process. Loaded mod DLLs are listed, and AMD64 stacks
// are unwound so a mod is only named when a written rule finds a frame.

struct CrashDumpInspect {
    bool dumpFound = false;
    std::vector<std::wstring> loadedModFiles;
    std::vector<std::wstring> implicatedModFiles;
};

// Looks under each user's CrashDumps folder and, if needed, WER report
// folders. Retries only when waitForDump is set, because a fresh event 1000
// can be logged before the dump file is closed.
CrashDumpInspect InspectExplorerCrashDump(DWORD processId,
                                          ULONGLONG crashTime,
                                          PCWSTR faultingModule,
                                          bool waitForDump);
