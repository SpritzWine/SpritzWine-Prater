/* ntsync x new-WoW64 discriminator.
 * Each subtest is watchdogged: a lost wakeup shows up as HANG, not a hang of the harness.
 */
#include <windows.h>
#include <stdio.h>

#define ITERS 20000
#define NTHREADS 8
#define WATCHDOG_MS 10000

static int failures;

static void report(const char *name, DWORD started, BOOL ok)
{
    printf("  %-28s %s  (%lu ms)\n", name, ok ? "OK  " : "HANG/FAIL", GetTickCount() - started);
    fflush(stdout);
    if (!ok) failures++;
}

/* --- 1. ping-pong on two auto-reset events (CEF/Chromium task-runner shape) --- */
static HANDLE ev_a, ev_b;
static DWORD WINAPI pong(LPVOID arg)
{
    int i;
    for (i = 0; i < ITERS; i++)
    {
        if (WaitForSingleObject(ev_a, WATCHDOG_MS) != WAIT_OBJECT_0) return 1;
        SetEvent(ev_b);
    }
    return 0;
}
static void test_pingpong(void)
{
    DWORD t0 = GetTickCount(), rc = 0;
    HANDLE th;
    int i;
    BOOL ok = TRUE;
    ev_a = CreateEventW(NULL, FALSE, FALSE, NULL);
    ev_b = CreateEventW(NULL, FALSE, FALSE, NULL);
    th = CreateThread(NULL, 0, pong, NULL, 0, NULL);
    for (i = 0; i < ITERS && ok; i++)
    {
        SetEvent(ev_a);
        if (WaitForSingleObject(ev_b, WATCHDOG_MS) != WAIT_OBJECT_0) ok = FALSE;
    }
    if (WaitForSingleObject(th, WATCHDOG_MS) != WAIT_OBJECT_0) ok = FALSE;
    GetExitCodeThread(th, &rc);
    if (rc) ok = FALSE;
    report("event ping-pong", t0, ok);
    CloseHandle(th); CloseHandle(ev_a); CloseHandle(ev_b);
}

/* --- 2. WaitForMultipleObjects(WaitAny) over a handle set --- */
static void test_wfmo_any(void)
{
    DWORD t0 = GetTickCount();
    HANDLE h[NTHREADS];
    int i, j;
    BOOL ok = TRUE;
    for (i = 0; i < NTHREADS; i++) h[i] = CreateEventW(NULL, FALSE, FALSE, NULL);
    for (j = 0; j < ITERS / 10 && ok; j++)
    {
        i = j % NTHREADS;
        SetEvent(h[i]);
        if (WaitForMultipleObjects(NTHREADS, h, FALSE, WATCHDOG_MS) != (DWORD)(WAIT_OBJECT_0 + i)) ok = FALSE;
    }
    report("WaitForMultipleObjects any", t0, ok);
    for (i = 0; i < NTHREADS; i++) CloseHandle(h[i]);
}

/* --- 3. WaitAll --- */
static void test_wfmo_all(void)
{
    DWORD t0 = GetTickCount();
    HANDLE h[NTHREADS];
    int i, j;
    BOOL ok = TRUE;
    for (i = 0; i < NTHREADS; i++) h[i] = CreateEventW(NULL, FALSE, FALSE, NULL);
    for (j = 0; j < ITERS / 100 && ok; j++)
    {
        for (i = 0; i < NTHREADS; i++) SetEvent(h[i]);
        if (WaitForMultipleObjects(NTHREADS, h, TRUE, WATCHDOG_MS) != WAIT_OBJECT_0) ok = FALSE;
    }
    report("WaitForMultipleObjects all", t0, ok);
    for (i = 0; i < NTHREADS; i++) CloseHandle(h[i]);
}

/* --- 4. alertable wait + QueueUserAPC (Chromium message pump uses this) --- */
static volatile LONG apc_count;
static void CALLBACK apc_fn(ULONG_PTR arg) { InterlockedIncrement(&apc_count); }
/* NB: several queued APCs can be drained by a single alertable wait, so the
 * thread must loop on the delivered count, not on the number of wakeups. */
#define APC_TOTAL (ITERS / 10)
static HANDLE apc_ready, apc_target;
static DWORD WINAPI apc_thread(LPVOID arg)
{
    SetEvent(apc_ready);
    while (apc_count < APC_TOTAL)
    {
        /* alertable wait on a never-signaled event: only an APC can break it */
        DWORD r = WaitForSingleObjectEx(apc_target, WATCHDOG_MS, TRUE);
        if (r != WAIT_IO_COMPLETION) return 1;  /* timeout => APC never arrived */
    }
    return 0;
}
static void test_apc(void)
{
    DWORD t0 = GetTickCount(), rc = 0;
    HANDLE th;
    int i;
    BOOL ok = TRUE;
    apc_count = 0;
    apc_ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    apc_target = CreateEventW(NULL, FALSE, FALSE, NULL);  /* never signaled */
    th = CreateThread(NULL, 0, apc_thread, NULL, 0, NULL);
    WaitForSingleObject(apc_ready, WATCHDOG_MS);
    for (i = 0; i < APC_TOTAL; i++)
        while (!QueueUserAPC(apc_fn, th, 0)) Sleep(0);
    if (WaitForSingleObject(th, WATCHDOG_MS) != WAIT_OBJECT_0) ok = FALSE;
    GetExitCodeThread(th, &rc);
    if (rc) ok = FALSE;
    if (apc_count != APC_TOTAL) ok = FALSE;
    report("alertable wait + APC", t0, ok);
    CloseHandle(th); CloseHandle(apc_ready); CloseHandle(apc_target);
}

/* --- 5. MsgWaitForMultipleObjectsEx: the CEF UI pump --- */
/* NB: signals to an auto-reset event coalesce if the pump is not yet waiting,
 * so the poker handshakes on an ack event: exactly one wakeup per poke. */
#define MSG_TOTAL (ITERS / 20)
static HANDLE msg_ev, msg_ack;
static DWORD msg_tid;
static DWORD WINAPI msg_poker(LPVOID arg)
{
    int i;
    for (i = 0; i < MSG_TOTAL; i++)
    {
        if (i & 1) SetEvent(msg_ev);
        else if (!PostThreadMessageW(msg_tid, WM_USER, 0, 0)) return 1;
        if (WaitForSingleObject(msg_ack, WATCHDOG_MS) != WAIT_OBJECT_0) return 1;
    }
    return 0;
}
static void test_msgpump(void)
{
    DWORD t0 = GetTickCount(), rc = 0;
    HANDLE th;
    MSG msg;
    int got = 0;
    BOOL ok = TRUE;
    msg_ev  = CreateEventW(NULL, FALSE, FALSE, NULL);
    msg_ack = CreateEventW(NULL, FALSE, FALSE, NULL);
    msg_tid = GetCurrentThreadId();
    PeekMessageW(&msg, NULL, 0, 0, PM_NOREMOVE);  /* force the queue to exist */
    th = CreateThread(NULL, 0, msg_poker, NULL, 0, NULL);
    while (got < MSG_TOTAL && ok)
    {
        DWORD r = MsgWaitForMultipleObjectsEx(1, &msg_ev, WATCHDOG_MS, QS_ALLINPUT,
                                              MWMO_ALERTABLE | MWMO_INPUTAVAILABLE);
        if (r == WAIT_OBJECT_0) { got++; SetEvent(msg_ack); }
        else if (r == WAIT_OBJECT_0 + 1)
        {
            while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) { got++; SetEvent(msg_ack); }
        }
        else if (r == WAIT_IO_COMPLETION) continue;
        else ok = FALSE;  /* timeout => lost wakeup */
    }
    if (WaitForSingleObject(th, WATCHDOG_MS) != WAIT_OBJECT_0) ok = FALSE;
    GetExitCodeThread(th, &rc);
    if (rc) ok = FALSE;
    report("MsgWaitForMultipleObjectsEx", t0, ok);
    CloseHandle(th); CloseHandle(msg_ev); CloseHandle(msg_ack);
}

/* --- 6. mutex + semaphore contention --- */
static HANDLE mtx, sem;
static DWORD WINAPI mutex_thread(LPVOID arg)
{
    int i;
    for (i = 0; i < ITERS / 10; i++)
    {
        if (WaitForSingleObject(mtx, WATCHDOG_MS) != WAIT_OBJECT_0) return 1;
        ReleaseMutex(mtx);
        if (WaitForSingleObject(sem, WATCHDOG_MS) != WAIT_OBJECT_0) return 1;
        ReleaseSemaphore(sem, 1, NULL);
    }
    return 0;
}
static void test_mutex_sem(void)
{
    DWORD t0 = GetTickCount(), rc = 0;
    HANDLE th[NTHREADS];
    int i;
    BOOL ok = TRUE;
    mtx = CreateMutexW(NULL, FALSE, NULL);
    sem = CreateSemaphoreW(NULL, 2, 2, NULL);
    for (i = 0; i < NTHREADS; i++) th[i] = CreateThread(NULL, 0, mutex_thread, NULL, 0, NULL);
    for (i = 0; i < NTHREADS; i++)
    {
        if (WaitForSingleObject(th[i], WATCHDOG_MS * 3) != WAIT_OBJECT_0) ok = FALSE;
        else { GetExitCodeThread(th[i], &rc); if (rc) ok = FALSE; }
        CloseHandle(th[i]);
    }
    report("mutex + semaphore", t0, ok);
    CloseHandle(mtx); CloseHandle(sem);
}

/* --- 7. cross-process: signal an event owned by a child of the other bitness ---
 * (run with "child <event-name>") */
static void test_named_crossproc(const char *peer_exe)
{
    DWORD t0 = GetTickCount();
    STARTUPINFOA si = { sizeof(si) };
    PROCESS_INFORMATION pi;
    char cmd[512];
    HANDLE ready, go;
    BOOL ok = TRUE;
    int i;

    ready = CreateEventW(NULL, FALSE, FALSE, L"Global\\swp_ready");
    go    = CreateEventW(NULL, FALSE, FALSE, L"Global\\swp_go");
    snprintf(cmd, sizeof(cmd), "\"%s\" child", peer_exe);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
    {
        printf("  %-28s SKIP (no peer)\n", "cross-bitness named event");
        return;
    }
    for (i = 0; i < 200 && ok; i++)
    {
        SetEvent(go);
        if (WaitForSingleObject(ready, WATCHDOG_MS) != WAIT_OBJECT_0) ok = FALSE;
    }
    report("cross-bitness named event", t0, ok);
    TerminateProcess(pi.hProcess, 0);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    CloseHandle(ready); CloseHandle(go);
}

static int run_child(void)
{
    HANDLE ready = CreateEventW(NULL, FALSE, FALSE, L"Global\\swp_ready");
    HANDLE go    = CreateEventW(NULL, FALSE, FALSE, L"Global\\swp_go");
    for (;;)
    {
        if (WaitForSingleObject(go, 30000) != WAIT_OBJECT_0) return 1;
        SetEvent(ready);
    }
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "child")) return run_child();

    printf("== synctest %d-bit, pid %lu ==\n", (int)(sizeof(void *) * 8), GetCurrentProcessId());
    fflush(stdout);

    test_pingpong();
    test_wfmo_any();
    test_wfmo_all();
    test_apc();
    test_msgpump();
    test_mutex_sem();
    if (argc > 2) test_named_crossproc(argv[2]);

    printf("== %d failure(s) ==\n", failures);
    return failures ? 1 : 0;
}
