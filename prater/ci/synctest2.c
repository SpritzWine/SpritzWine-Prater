/* Round 2: objects that WINESERVER signals on the app's behalf.
 * Round 1 proved app-signaled primitives (event/mutex/sem/APC/msgqueue) are fine
 * under ntsync in both bitnesses. These are the ones where the server has to
 * mirror the signal into the ntsync object -- the lost-wakeup candidates.
 * CEF/Ubisoft Connect IPC = named pipes + overlapped I/O + completion ports.
 */
#include <windows.h>
#include <stdio.h>

#define WATCHDOG_MS 10000
#define ROUNDS 2000

static int failures;

static void report(const char *name, DWORD started, BOOL ok)
{
    printf("  %-30s %s  (%lu ms)\n", name, ok ? "OK  " : "HANG/FAIL", GetTickCount() - started);
    fflush(stdout);
    if (!ok) failures++;
}

/* --- 1. overlapped named pipe, completion delivered via the OVERLAPPED hEvent --- */
static const WCHAR *PIPE = L"\\\\.\\pipe\\swp_synctest";
static DWORD WINAPI pipe_server(LPVOID arg)
{
    HANDLE p = CreateNamedPipeW(PIPE, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT,
                                1, 4096, 4096, 0, NULL);
    char buf[16];
    DWORD n;
    int i;
    if (p == INVALID_HANDLE_VALUE) return 1;
    if (!ConnectNamedPipe(p, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) return 1;
    for (i = 0; i < ROUNDS; i++)
    {
        if (!ReadFile(p, buf, 4, &n, NULL)) return 1;
        if (!WriteFile(p, "pong", 4, &n, NULL)) return 1;
    }
    CloseHandle(p);
    return 0;
}
static void test_overlapped_pipe_event(void)
{
    DWORD t0 = GetTickCount(), n;
    HANDLE th, p;
    OVERLAPPED ov = {0};
    char buf[16];
    BOOL ok = TRUE;
    int i;

    th = CreateThread(NULL, 0, pipe_server, NULL, 0, NULL);
    for (i = 0; i < 100; i++)
    {
        if (WaitNamedPipeW(PIPE, 100)) break;
        Sleep(10);
    }
    p = CreateFileW(PIPE, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                    FILE_FLAG_OVERLAPPED, NULL);
    if (p == INVALID_HANDLE_VALUE) { report("overlapped pipe (hEvent)", t0, FALSE); return; }

    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    for (i = 0; i < ROUNDS && ok; i++)
    {
        ResetEvent(ov.hEvent);
        if (!WriteFile(p, "ping", 4, NULL, &ov) && GetLastError() != ERROR_IO_PENDING) { ok = FALSE; break; }
        /* the server completes the async and must signal ov.hEvent */
        if (WaitForSingleObject(ov.hEvent, WATCHDOG_MS) != WAIT_OBJECT_0) { ok = FALSE; break; }
        if (!GetOverlappedResult(p, &ov, &n, FALSE)) { ok = FALSE; break; }

        ResetEvent(ov.hEvent);
        if (!ReadFile(p, buf, 4, NULL, &ov) && GetLastError() != ERROR_IO_PENDING) { ok = FALSE; break; }
        if (WaitForSingleObject(ov.hEvent, WATCHDOG_MS) != WAIT_OBJECT_0) { ok = FALSE; break; }
        if (!GetOverlappedResult(p, &ov, &n, FALSE)) { ok = FALSE; break; }
    }
    report("overlapped pipe (hEvent)", t0, ok);
    CloseHandle(ov.hEvent); CloseHandle(p);
    WaitForSingleObject(th, WATCHDOG_MS); CloseHandle(th);
}

/* --- 2. same, but the file handle itself is the wait object (no hEvent) --- */
static const WCHAR *PIPE2 = L"\\\\.\\pipe\\swp_synctest2";
static DWORD WINAPI pipe_server2(LPVOID arg)
{
    HANDLE p = CreateNamedPipeW(PIPE2, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT,
                                1, 4096, 4096, 0, NULL);
    char buf[16];
    DWORD n;
    int i;
    if (p == INVALID_HANDLE_VALUE) return 1;
    if (!ConnectNamedPipe(p, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) return 1;
    for (i = 0; i < ROUNDS; i++)
    {
        if (!ReadFile(p, buf, 4, &n, NULL)) return 1;
        if (!WriteFile(p, "pong", 4, &n, NULL)) return 1;
    }
    CloseHandle(p);
    return 0;
}
static void test_overlapped_pipe_handle(void)
{
    DWORD t0 = GetTickCount(), n;
    HANDLE th, p;
    OVERLAPPED ov = {0};
    char buf[16];
    BOOL ok = TRUE;
    int i;

    th = CreateThread(NULL, 0, pipe_server2, NULL, 0, NULL);
    for (i = 0; i < 100; i++) { if (WaitNamedPipeW(PIPE2, 100)) break; Sleep(10); }
    p = CreateFileW(PIPE2, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                    FILE_FLAG_OVERLAPPED, NULL);
    if (p == INVALID_HANDLE_VALUE) { report("overlapped pipe (file handle)", t0, FALSE); return; }

    for (i = 0; i < ROUNDS && ok; i++)
    {
        if (!WriteFile(p, "ping", 4, NULL, &ov) && GetLastError() != ERROR_IO_PENDING) { ok = FALSE; break; }
        if (WaitForSingleObject(p, WATCHDOG_MS) != WAIT_OBJECT_0) { ok = FALSE; break; }
        if (!GetOverlappedResult(p, &ov, &n, FALSE)) { ok = FALSE; break; }

        if (!ReadFile(p, buf, 4, NULL, &ov) && GetLastError() != ERROR_IO_PENDING) { ok = FALSE; break; }
        if (WaitForSingleObject(p, WATCHDOG_MS) != WAIT_OBJECT_0) { ok = FALSE; break; }
        if (!GetOverlappedResult(p, &ov, &n, FALSE)) { ok = FALSE; break; }
    }
    report("overlapped pipe (file handle)", t0, ok);
    CloseHandle(p);
    WaitForSingleObject(th, WATCHDOG_MS); CloseHandle(th);
}

/* --- 3. waitable timer (server-signaled) --- */
static void test_waitable_timer(void)
{
    DWORD t0 = GetTickCount();
    HANDLE tm = CreateWaitableTimerW(NULL, FALSE, NULL);
    LARGE_INTEGER due;
    BOOL ok = TRUE;
    int i;
    for (i = 0; i < 50 && ok; i++)
    {
        due.QuadPart = -10000LL;  /* 1 ms */
        if (!SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE)) { ok = FALSE; break; }
        if (WaitForSingleObject(tm, WATCHDOG_MS) != WAIT_OBJECT_0) ok = FALSE;
    }
    report("waitable timer", t0, ok);
    CloseHandle(tm);
}

/* --- 4. process handle as a wait object (server signals it on exit) --- */
static void test_process_wait(void)
{
    DWORD t0 = GetTickCount();
    BOOL ok = TRUE;
    int i;
    for (i = 0; i < 10 && ok; i++)
    {
        STARTUPINFOA si = { sizeof(si) };
        PROCESS_INFORMATION pi;
        char cmd[] = "cmd.exe /c exit 0";
        if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
        { ok = FALSE; break; }
        if (WaitForSingleObject(pi.hProcess, WATCHDOG_MS) != WAIT_OBJECT_0) ok = FALSE;
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    }
    report("process handle wait", t0, ok);
}

/* --- 5. I/O completion port (CEF IPC) --- */
static HANDLE iocp, iocp_pipe_srv;
static const WCHAR *PIPE3 = L"\\\\.\\pipe\\swp_synctest3";
static DWORD WINAPI iocp_server(LPVOID arg)
{
    char buf[16];
    DWORD n;
    int i;
    if (!ConnectNamedPipe(iocp_pipe_srv, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) return 1;
    for (i = 0; i < ROUNDS; i++)
        if (!ReadFile(iocp_pipe_srv, buf, 4, &n, NULL)) return 1;
    return 0;
}
static void test_iocp(void)
{
    DWORD t0 = GetTickCount(), n;
    HANDLE th, p;
    OVERLAPPED ov = {0}, *pov;
    ULONG_PTR key;
    BOOL ok = TRUE;
    int i;

    iocp_pipe_srv = CreateNamedPipeW(PIPE3, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT,
                                     1, 4096, 4096, 0, NULL);
    if (iocp_pipe_srv == INVALID_HANDLE_VALUE) { report("I/O completion port", t0, FALSE); return; }
    th = CreateThread(NULL, 0, iocp_server, NULL, 0, NULL);
    for (i = 0; i < 100; i++) { if (WaitNamedPipeW(PIPE3, 100)) break; Sleep(10); }
    p = CreateFileW(PIPE3, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                    FILE_FLAG_OVERLAPPED, NULL);
    if (p == INVALID_HANDLE_VALUE) { report("I/O completion port", t0, FALSE); return; }

    iocp = CreateIoCompletionPort(p, NULL, 0xf00d, 0);
    if (!iocp) { report("I/O completion port", t0, FALSE); return; }

    for (i = 0; i < ROUNDS && ok; i++)
    {
        if (!WriteFile(p, "ping", 4, NULL, &ov) && GetLastError() != ERROR_IO_PENDING) { ok = FALSE; break; }
        if (!GetQueuedCompletionStatus(iocp, &n, &key, &pov, WATCHDOG_MS)) { ok = FALSE; break; }
    }
    report("I/O completion port", t0, ok);
    CloseHandle(p); CloseHandle(iocp);
    WaitForSingleObject(th, WATCHDOG_MS);
    CloseHandle(th); CloseHandle(iocp_pipe_srv);
}

int main(void)
{
    printf("== synctest2 (server-signaled objects) %d-bit, pid %lu ==\n",
           (int)(sizeof(void *) * 8), GetCurrentProcessId());
    fflush(stdout);

    test_overlapped_pipe_event();
    test_overlapped_pipe_handle();
    test_waitable_timer();
    test_process_wait();
    test_iocp();

    printf("== %d failure(s) ==\n", failures);
    return failures ? 1 : 0;
}
