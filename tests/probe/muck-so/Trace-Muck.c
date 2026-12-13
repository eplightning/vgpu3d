#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

int wmain(int argc, wchar_t **argv)
{
    if (argc != 4 || _wcsicmp(wcsrchr(argv[1], L'\\') ? wcsrchr(argv[1], L'\\') + 1 : argv[1], L"Muck.exe"))
        return 2;
    WCHAR cmd[4096];
    if (swprintf(cmd, 4096, L"\"%ls\" -force-d3d11 %ls -screen-fullscreen 0 -screen-width 1280 -screen-height 720 -logFile \"%ls\"", argv[1], argv[2], argv[3]) < 0)
        return 2;
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, L"DBWIN_BUFFER");
    if (map && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(map);
        map = NULL;
    }
    const DWORD *buf = map ? MapViewOfFile(map, FILE_MAP_READ, 0, 0, 4096) : NULL;
    HANDLE ready = buf ? CreateEventW(NULL, FALSE, FALSE, L"DBWIN_BUFFER_READY") : NULL;
    HANDLE data = ready ? CreateEventW(NULL, FALSE, FALSE, L"DBWIN_DATA_READY") : NULL;
    STARTUPINFOW si = { .cb = sizeof(si) };
    si.dwFlags = STARTF_USESTDHANDLES; si.hStdInput = GetStdHandle(STD_INPUT_HANDLE); si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE); si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(argv[1], cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        fprintf(stderr,"Launch failed %lu\n",GetLastError());
        return 2;
    }
    CloseHandle(pi.hThread);
    printf("Muck PID=%lu debugStrings=%d\n", pi.dwProcessId, data != NULL);
    fflush(stdout);
    HANDLE handles[] = { pi.hProcess, data };
    ULONGLONG start = GetTickCount64();
    if (data) SetEvent(ready);
    for (;;) {
        DWORD r = WaitForMultipleObjects(data ? 2 : 1, handles, FALSE, 250);
        if (r == WAIT_OBJECT_0 || r == WAIT_FAILED) break;
        if (r == WAIT_OBJECT_0 + 1) {
            const char *msg = (const char *)(buf + 1);
            if (*buf == pi.dwProcessId && !strncmp(msg, "Triton:", 7)) {
                printf("%llu ms %.4092s", GetTickCount64()-start, msg);
                fflush(stdout);
            }
            SetEvent(ready);
        }
        if (GetTickCount64() - start > 60000) break;
    }
    DWORD exitCode = STILL_ACTIVE;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    printf("Muck exit=%lu elapsed=%llu ms\n",exitCode,GetTickCount64()-start);
    return exitCode == STILL_ACTIVE ? 3 : 0;
}
