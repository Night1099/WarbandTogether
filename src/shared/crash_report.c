#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <string.h>
#include "crash_report.h"
#include "crash_ring.h"
#include "crash_watchdog.h"
#include "crash_classify.h"
#include "module_dir.h"

static crash_ring_t g_ring;

void crash_ring_write(const char *msg) {
    crash_ring_put(&g_ring, msg);
}

/* ------------------------------------------------------------------ */
/*  State                                                              */
/* ------------------------------------------------------------------ */

static PVOID      g_veh_handle = NULL;
static HINSTANCE  g_dll_instance = NULL;
static coop_mode_t g_mode = COOP_HOST;
static volatile LONG g_crash_handling = 0;

/* Watchdog state. Thread-affine setup waits for the first heartbeat:
   crash_init runs in DllMain on the winmm loader's short-lived thread,
   not on the game's main thread, so its current thread is the wrong one. */
static volatile LONG g_heartbeat = 0;
static HANDLE g_main_thread = NULL;
static DWORD  g_main_thread_id = 0;
static HANDLE g_watchdog_thread = NULL;
static volatile LONG g_watchdog_running = 0;

static LONG CALLBACK crash_veh_handler(PEXCEPTION_POINTERS pExInfo);
static void make_crash_path(char *buf, int buf_size, const char *ext);
static void write_minidump(PEXCEPTION_POINTERS pExInfo, DWORD thread_id,
                           const char *path);
static void write_text_report(PEXCEPTION_POINTERS pExInfo, const char *path,
                              const char *dmp_path);

/* ------------------------------------------------------------------ */
/*  Init / Shutdown                                                    */
/* ------------------------------------------------------------------ */

void crash_heartbeat(void) {
    /* Runs on the game's main thread (frame hook). The handle is published
       before the first beat, and the watchdog acts only after a beat. */
    if (!g_main_thread) {
        ULONG stack_size = 32768;  /* room for the VEH on a stack overflow */
        HANDLE h = NULL;
        SetThreadStackGuarantee(&stack_size);
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                        GetCurrentProcess(), &h,
                        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0);
        g_main_thread_id = GetCurrentThreadId();
        InterlockedExchangePointer((PVOID volatile *)&g_main_thread, h);
    }
    InterlockedIncrement(&g_heartbeat);
}

static DWORD WINAPI watchdog_thread(LPVOID param) {
    crash_watchdog_t wd = { 0, 0 };
    (void)param;

    while (g_watchdog_running) {
        Sleep(CRASH_WATCHDOG_INTERVAL_MS);
        if (!g_watchdog_running) break;

        if (crash_watchdog_tick(&wd, g_heartbeat) && g_main_thread) {
            char dmp_path[MAX_PATH];
            char txt_path[MAX_PATH];
            CONTEXT ctx;

            if (InterlockedCompareExchange(&g_crash_handling, 1, 0) != 0)
                break;

            if (SuspendThread(g_main_thread) == (DWORD)-1) {
                g_crash_handling = 0;
                crash_watchdog_rearm(&wd, g_heartbeat);
                continue;
            }
            ctx.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(g_main_thread, &ctx)) {
                EXCEPTION_RECORD rec;
                EXCEPTION_POINTERS ep;
                memset(&rec, 0, sizeof(rec));
                rec.ExceptionCode = 0xDEAD0001;
                rec.ExceptionAddress = (PVOID)(DWORD_PTR)ctx.Eip;
                ep.ExceptionRecord = &rec;
                ep.ContextRecord = &ctx;

                make_crash_path(dmp_path, MAX_PATH, ".dmp");
                make_crash_path(txt_path, MAX_PATH, ".txt");
                write_minidump(&ep, g_main_thread_id, dmp_path);
                write_text_report(&ep, txt_path, dmp_path);
            }
            { extern void coop_flush_log(void); coop_flush_log(); }

            ResumeThread(g_main_thread);
            g_crash_handling = 0;
            crash_watchdog_rearm(&wd, g_heartbeat);
        }
    }
    return 0;
}

void crash_init(HINSTANCE dll_instance, coop_mode_t mode) {
    g_dll_instance = dll_instance;
    g_mode = mode;
    g_veh_handle = AddVectoredExceptionHandler(1, crash_veh_handler);

    g_watchdog_running = 1;
    g_watchdog_thread = CreateThread(NULL, 0, watchdog_thread, NULL, 0, NULL);
}

void crash_shutdown(void) {
    g_watchdog_running = 0;
    if (g_watchdog_thread) {
        WaitForSingleObject(g_watchdog_thread, CRASH_WATCHDOG_INTERVAL_MS + 1000);
        CloseHandle(g_watchdog_thread);
        g_watchdog_thread = NULL;
    }
    if (g_main_thread) {
        CloseHandle(g_main_thread);
        g_main_thread = NULL;
    }
    if (g_veh_handle) {
        RemoveVectoredExceptionHandler(g_veh_handle);
        g_veh_handle = NULL;
    }
}

/* ------------------------------------------------------------------ */
/*  Output path helper                                                 */
/* ------------------------------------------------------------------ */

static void get_output_dir(char *buf, int buf_size) {
    GetModuleFileNameA(g_dll_instance, buf, buf_size);
    module_dir(buf);
}

static void make_crash_path(char *buf, int buf_size, const char *ext) {
    SYSTEMTIME st;
    char dir[MAX_PATH];
    GetLocalTime(&st);
    get_output_dir(dir, MAX_PATH);
    wsprintfA(buf, "%swarband_coop_crash_%04d%02d%02d_%02d%02d%02d%s",
              dir, st.wYear, st.wMonth, st.wDay,
              st.wHour, st.wMinute, st.wSecond, ext);
}

/* ------------------------------------------------------------------ */
/*  Minidump writer                                                    */
/* ------------------------------------------------------------------ */

typedef BOOL (WINAPI *MiniDumpWriteDump_t)(
    HANDLE hProcess, DWORD ProcessId, HANDLE hFile,
    DWORD DumpType, PVOID ExceptionParam,
    PVOID UserStreamParam, PVOID CallbackParam);

#pragma pack(push, 4)
typedef struct {
    DWORD  ThreadId;
    PEXCEPTION_POINTERS ExceptionPointers;
    BOOL   ClientPointers;
} MINI_EXCEPTION_INFO;
#pragma pack(pop)

#define MINI_WITH_DATA_SEGS   0x00000001
#define MINI_WITH_THREAD_INFO 0x00001000

static void write_minidump(PEXCEPTION_POINTERS pExInfo, DWORD thread_id,
                           const char *path) {
    HMODULE hDbgHelp;
    MiniDumpWriteDump_t pMiniDumpWriteDump;
    HANDLE hFile;
    MINI_EXCEPTION_INFO mei;

    hDbgHelp = LoadLibraryA("dbghelp.dll");
    if (!hDbgHelp) return;

    pMiniDumpWriteDump = (MiniDumpWriteDump_t)GetProcAddress(hDbgHelp, "MiniDumpWriteDump");
    if (!pMiniDumpWriteDump) { FreeLibrary(hDbgHelp); return; }

    hFile = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) { FreeLibrary(hDbgHelp); return; }

    mei.ThreadId = thread_id;  /* the thread pExInfo's context belongs to */
    mei.ExceptionPointers = pExInfo;
    mei.ClientPointers = FALSE;  /* in-process handler, not a debugger */

    pMiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hFile,
                       MINI_WITH_DATA_SEGS | MINI_WITH_THREAD_INFO,
                       &mei, NULL, NULL);

    CloseHandle(hFile);
    FreeLibrary(hDbgHelp);
}

/* ------------------------------------------------------------------ */
/*  Text crash report                                                  */
/* ------------------------------------------------------------------ */

static int safe_readable(const void *addr) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(addr, &mbi, sizeof(mbi))) return 0;
    if (mbi.State != MEM_COMMIT) return 0;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
    return 1;
}

static void write_text_report(PEXCEPTION_POINTERS pExInfo, const char *path,
                              const char *dmp_path) {
    HANDLE hFile;
    char line[1024];
    int len;
    DWORD written;
    CONTEXT *ctx = pExInfo->ContextRecord;
    EXCEPTION_RECORD *rec = pExInfo->ExceptionRecord;
    SYSTEMTIME st;
    HMODULE mods[256];
    DWORD mod_bytes;
    int i, count;

    hFile = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return;

#define EMIT(fmt, ...) do { \
    len = wsprintfA(line, fmt, __VA_ARGS__); \
    if (len > 0) WriteFile(hFile, line, len, &written, NULL); \
} while(0)
#define EMITS(s) WriteFile(hFile, s, lstrlenA(s), &written, NULL)

    /* Header */
    GetLocalTime(&st);
    EMIT("=== WARBAND CO-OP CRASH REPORT ===\r\nTimestamp: %04d-%02d-%02d %02d:%02d:%02d\r\n",
         st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    EMIT("Mode: %s\r\n\r\n", g_mode == COOP_HOST ? "host" : "battle");

    /* Exception */
    EMITS("--- Exception ---\r\n");
    EMIT("Code: 0x%08X\r\nAddress: 0x%08X\r\n",
         rec->ExceptionCode, (DWORD)rec->ExceptionAddress);
    if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        rec->NumberParameters >= 2) {
        EMIT("%s of 0x%08X\r\n", crash_av_op(rec->ExceptionInformation[0]),
             (DWORD)rec->ExceptionInformation[1]);
    }

    /* Registers */
    EMITS("\r\n--- Registers ---\r\n");
    EMIT("EAX=%08X EBX=%08X ECX=%08X EDX=%08X\r\n", ctx->Eax, ctx->Ebx, ctx->Ecx, ctx->Edx);
    EMIT("ESI=%08X EDI=%08X EBP=%08X ESP=%08X\r\n", ctx->Esi, ctx->Edi, ctx->Ebp, ctx->Esp);
    EMIT("EIP=%08X EFLAGS=%08X\r\n", ctx->Eip, ctx->EFlags);

    /* Stack */
    EMITS("\r\n--- Stack (top 64 dwords) ---\r\n");
    if (safe_readable((void *)ctx->Esp)) {
        DWORD *sp = (DWORD *)ctx->Esp;
        for (i = 0; i < 64; i += 4) {
            EMIT("%08X: %08X %08X %08X %08X\r\n",
                 (DWORD)(sp + i), sp[i], sp[i+1], sp[i+2], sp[i+3]);
        }
    } else {
        EMITS("(stack not readable)\r\n");
    }

    /* Modules */
    EMITS("\r\n--- Modules ---\r\n");
    if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &mod_bytes)) {
        int nmod = mod_bytes / sizeof(HMODULE);
        for (i = 0; i < nmod && i < 256; i++) {
            MODULEINFO mi;
            char name[MAX_PATH];
            if (K32GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof(mi)) &&
                GetModuleFileNameExA(GetCurrentProcess(), mods[i], name, MAX_PATH)) {
                char *slash = strrchr(name, '\\');
                EMIT("%-30s base=%08X size=%08X\r\n",
                     slash ? slash + 1 : name, (DWORD)mi.lpBaseOfDll, mi.SizeOfImage);
            }
        }
    }

    /* Ring buffer */
    EMITS("\r\n--- Recent Log (oldest first) ---\r\n");
    count = crash_ring_count(&g_ring);
    for (i = 0; i < count; i++) {
        const char *entry = crash_ring_line(&g_ring, i);
        if (entry[0]) {
            EMIT("[%3d] %s", i + 1, entry);
        }
    }

    /* Dump path */
    EMIT("\r\n--- Dump File ---\r\n%s\r\n", dmp_path);

#undef EMIT
#undef EMITS

    CloseHandle(hFile);
}

/* ------------------------------------------------------------------ */
/*  VEH Handler                                                        */
/* ------------------------------------------------------------------ */

static LONG CALLBACK crash_veh_handler(PEXCEPTION_POINTERS pExInfo) {
    if (!crash_is_fatal(pExInfo->ExceptionRecord->ExceptionCode))
        return EXCEPTION_CONTINUE_SEARCH;

    if (InterlockedCompareExchange(&g_crash_handling, 1, 0) != 0)
        return EXCEPTION_CONTINUE_SEARCH;

    {
        char dmp_path[MAX_PATH];
        char txt_path[MAX_PATH];
        make_crash_path(dmp_path, MAX_PATH, ".dmp");
        make_crash_path(txt_path, MAX_PATH, ".txt");
        write_minidump(pExInfo, GetCurrentThreadId(), dmp_path);
        write_text_report(pExInfo, txt_path, dmp_path);
    }
    { extern void coop_flush_log(void); coop_flush_log(); }

    return EXCEPTION_CONTINUE_SEARCH;
}
