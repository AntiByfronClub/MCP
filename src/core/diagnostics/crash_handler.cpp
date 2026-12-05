#include "core/diagnostics/crash_handler.hpp"
#include "core/globals.hpp"

#include <Psapi.h>
#include <Windows.h>
#include <intrin.h>

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <mutex>

#pragma comment(lib, "Psapi.lib")

namespace CrashHandler
{
namespace
{
volatile LONG g_HandlingCrash = 0;
volatile LONG g_VehCount      = 0;

std::once_flag g_VehLockFlag;
CRITICAL_SECTION g_VehLock;

void EnsureVehLock()
{
    std::call_once(g_VehLockFlag, [] { InitializeCriticalSection(&g_VehLock); });
}

bool SafeRead(uintptr_t Address, uintptr_t& Result)
{
    Result = 0;
    __try
    {
        Result = *reinterpret_cast<const uintptr_t*>(Address);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void GetModuleName(uintptr_t Address, char* Out, size_t Size)
{
    if (!Out || !Size)
        return;
    Out[0] = '\0';

    HMODULE Module = nullptr;
    if (!GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(Address), &Module))
    {
        sprintf_s(Out, Size, "0x%llX", static_cast<unsigned long long>(Address));
        return;
    }

    char Path[MAX_PATH]{};
    if (!GetModuleFileNameA(Module, Path, MAX_PATH))
    {
        sprintf_s(Out, Size, "0x%llX", static_cast<unsigned long long>(Address));
        return;
    }

    const char* Name = strrchr(Path, '\\');
    Name = Name ? Name + 1 : Path;
    const uintptr_t Base = reinterpret_cast<uintptr_t>(Module);
    sprintf_s(Out, Size, "%s+0x%llX", Name, static_cast<unsigned long long>(Address - Base));
}

bool GetCrashFolder(wchar_t* Out, size_t Size)
{
    wchar_t Base[MAX_PATH]{};
    if (!ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Orion", Base, MAX_PATH))
        return false;
    CreateDirectoryW(Base, nullptr);
    if (!ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Orion\\Crashlogs", Out, static_cast<DWORD>(Size)))
        return false;
    CreateDirectoryW(Out, nullptr);
    return true;
}

void BuildLogPath(wchar_t* Out, size_t Size, const wchar_t* Prefix, bool Append = false)
{
    wchar_t Folder[MAX_PATH]{};
    if (!GetCrashFolder(Folder, MAX_PATH))
    {
        Out[0] = L'\0';
        return;
    }
    if (Append)
        swprintf_s(Out, Size, L"%s\\%s_%lu.log", Folder, Prefix, GetCurrentProcessId());
    else
        swprintf_s(Out, Size, L"%s\\%s_%lu_%lu.txt", Folder, Prefix, GetCurrentProcessId(), GetCurrentThreadId());
}

void WriteRegisters(FILE* File, const CONTEXT* Ctx)
{
    if (!File || !Ctx)
        return;
#ifdef _M_X64
    fprintf(File,
        "\nregisters:\n"
        "  RAX    = %016llX\n"
        "  RBX    = %016llX\n"
        "  RCX    = %016llX\n"
        "  RDX    = %016llX\n"
        "  RSI    = %016llX\n"
        "  RDI    = %016llX\n"
        "  RBP    = %016llX\n"
        "  RSP    = %016llX\n"
        "  RIP    = %016llX\n"
        "  R8     = %016llX\n"
        "  R9     = %016llX\n"
        "  R10    = %016llX\n"
        "  R11    = %016llX\n"
        "  R12    = %016llX\n"
        "  R13    = %016llX\n"
        "  R14    = %016llX\n"
        "  R15    = %016llX\n"
        "  EFLAGS = %08lX\n",
        Ctx->Rax, Ctx->Rbx, Ctx->Rcx, Ctx->Rdx,
        Ctx->Rsi, Ctx->Rdi, Ctx->Rbp, Ctx->Rsp,
        Ctx->Rip, Ctx->R8,  Ctx->R9,  Ctx->R10,
        Ctx->R11, Ctx->R12, Ctx->R13, Ctx->R14,
        Ctx->R15, Ctx->EFlags);
#endif
}

void WriteCallstack(FILE* File)
{
    if (!File)
        return;

    void* Frames[64]{};
    USHORT Count = RtlCaptureStackBackTrace(0, 64, Frames, nullptr);

    fprintf(File, "\ncallstack:\n");
    for (USHORT I = 0; I < Count; ++I)
    {
        char Symbol[512]{};
        GetModuleName(reinterpret_cast<uintptr_t>(Frames[I]), Symbol, sizeof(Symbol));
        fprintf(File, "  [%02u] %p  %s\n", I, Frames[I], Symbol);
    }
}

void WriteStack(FILE* File, const CONTEXT* Ctx)
{
    if (!File || !Ctx)
        return;
#ifdef _M_X64
    fprintf(File, "\nraw stack:\n");
    uintptr_t Stack = Ctx->Rsp;
    for (int I = 0; I < 64; ++I)
    {
        uintptr_t Value = 0;
        if (!SafeRead(Stack + (I * sizeof(uintptr_t)), Value))
            break;
        if (!Value)
            continue;
        char Symbol[512]{};
        GetModuleName(Value, Symbol, sizeof(Symbol));
        fprintf(File, "  [%02d] %016llX  %s\n", I, static_cast<unsigned long long>(Value), Symbol);
    }
#endif
}

void WriteModules(FILE* File)
{
    if (!File)
        return;

    HMODULE Modules[512]{};
    DWORD Needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), Modules, sizeof(Modules), &Needed))
        return;

    const DWORD Count = Needed / sizeof(HMODULE);
    fprintf(File, "\nloaded modules (%lu):\n", Count);
    for (DWORD I = 0; I < Count; ++I)
    {
        char Name[MAX_PATH]{};
        GetModuleFileNameA(Modules[I], Name, MAX_PATH);
        fprintf(File, "  %p  %s\n", static_cast<void*>(Modules[I]), Name);
    }
}

void WriteOrionState(FILE* File)
{
    if (!File)
        return;

    fprintf(File,
        "\norion state:\n"
        "  IsInitializedOnGame = %s\n"
        "  InitStage           = %d\n"
        "  JobStepLocked       = %s\n"
        "  LastDataModel       = 0x%llX\n"
        "  ScriptContext       = 0x%llX\n"
        "  StateGeneration     = %llu\n",
        Shared::IsInitializedOnGame.load() ? "true" : "false",
        Shared::InitStage,
        Shared::JobStepLocked.load() ? "true" : "false",
        static_cast<unsigned long long>(Shared::LastDataModel),
        static_cast<unsigned long long>(Shared::ScriptContext),
        static_cast<unsigned long long>(Shared::StateGeneration.load()));
}

void WriteException(FILE* File, EXCEPTION_POINTERS* Ep)
{
    if (!File || !Ep || !Ep->ExceptionRecord)
        return;

    const EXCEPTION_RECORD* Record  = Ep->ExceptionRecord;
    const CONTEXT*          Context = Ep->ContextRecord;

    char Address[512]{};
    GetModuleName(reinterpret_cast<uintptr_t>(Record->ExceptionAddress), Address, sizeof(Address));

    fprintf(File,
        "exception:\n"
        "  code       = 0x%08lX\n"
        "  flags      = 0x%08lX\n"
        "  address    = %s\n"
        "  parameters = %lu\n",
        Record->ExceptionCode, Record->ExceptionFlags, Address, Record->NumberParameters);

    for (DWORD I = 0; I < Record->NumberParameters && I < EXCEPTION_MAXIMUM_PARAMETERS; ++I)
        fprintf(File, "  param[%lu]  = 0x%llX\n", I, static_cast<unsigned long long>(Record->ExceptionInformation[I]));

    if (Record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && Record->NumberParameters >= 2)
    {
        const char* Type = Record->ExceptionInformation[0] == 0 ? "read"
                         : Record->ExceptionInformation[0] == 1 ? "write"
                                                                 : "execute";
        fprintf(File,
            "  access     = %s\n"
            "  fault addr = 0x%llX\n",
            Type, static_cast<unsigned long long>(Record->ExceptionInformation[1]));
    }

    WriteRegisters(File, Context);
    WriteCallstack(File);
    WriteStack(File, Context);
    WriteModules(File);
    WriteOrionState(File);
}

void WriteHeader(FILE* File, const char* Label)
{
    SYSTEMTIME Time{};
    GetLocalTime(&Time);
    fprintf(File,
        "========================================\n"
        "Orion Crash Log (%s)\n"
        "========================================\n\n"
        "time: %04u-%02u-%02u %02u:%02u:%02u.%03u\n"
        "pid:  %lu\n"
        "tid:  %lu\n\n",
        Label,
        Time.wYear, Time.wMonth, Time.wDay,
        Time.wHour, Time.wMinute, Time.wSecond, Time.wMilliseconds,
        GetCurrentProcessId(), GetCurrentThreadId());
}

FILE* OpenLogFile(const wchar_t* Path, bool Append = false)
{
    FILE* File = nullptr;
    _wfopen_s(&File, Path, Append ? L"a" : L"w");
    return File;
}

void WriteCrashNote(const char* Reason)
{
    wchar_t Path[MAX_PATH]{};
    BuildLogPath(Path, MAX_PATH, L"Veh", true);
    if (Path[0] == L'\0')
        return;

    FILE* File = OpenLogFile(Path, true);
    if (!File)
        return;

    SYSTEMTIME T{};
    GetLocalTime(&T);
    fprintf(File, "\n==== %s at %02u:%02u:%02u.%03u tid=%lu ====\n",
        Reason ? Reason : "abort/terminate",
        T.wHour, T.wMinute, T.wSecond, T.wMilliseconds, GetCurrentThreadId());
    fclose(File);
}

LONG WINAPI Handler(EXCEPTION_POINTERS* Ep)
{
    if (InterlockedCompareExchange(&g_HandlingCrash, 1, 0) != 0)
        return EXCEPTION_CONTINUE_SEARCH;

    wchar_t Path[MAX_PATH]{};
    BuildLogPath(Path, MAX_PATH, L"Crashlog");

    if (Path[0] != L'\0')
    {
        FILE* File = OpenLogFile(Path);
        if (File)
        {
            WriteHeader(File, "SEH");
            __try { WriteException(File, Ep); }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                fprintf(File, "\n[exception while writing crash info]\n");
            }
            fprintf(File, "\n========================================\n");
            fclose(File);

            __try
            {
                wchar_t Message[1024]{};
                swprintf_s(Message, L"A crash occurred.\n\nCrash log:\n%s", Path);
                MessageBoxW(nullptr, Message, L"Orion", MB_OK | MB_ICONERROR | MB_TOPMOST);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    }

    TerminateProcess(GetCurrentProcess(), 1);
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI ContinueHandler(EXCEPTION_POINTERS* Ep)
{
    if (!Ep || !Ep->ExceptionRecord)
        return EXCEPTION_CONTINUE_SEARCH;

    const DWORD Code = Ep->ExceptionRecord->ExceptionCode;
    if (Code != EXCEPTION_ACCESS_VIOLATION   &&
        Code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        Code != EXCEPTION_INT_DIVIDE_BY_ZERO  &&
        Code != EXCEPTION_STACK_OVERFLOW      &&
        Code != 0xC0000409)
        return EXCEPTION_CONTINUE_SEARCH;

    const uintptr_t ExcAddr = reinterpret_cast<uintptr_t>(Ep->ExceptionRecord->ExceptionAddress);
    if (ExcAddr >= 0xFFFFFFFFFFFF0000ULL)
        return EXCEPTION_CONTINUE_SEARCH;

    if (InterlockedCompareExchange(&g_HandlingCrash, 1, 0) != 0)
        return EXCEPTION_CONTINUE_SEARCH;

    wchar_t Path[MAX_PATH]{};
    BuildLogPath(Path, MAX_PATH, L"Crashlog");

    if (Path[0] != L'\0')
    {
        FILE* File = OpenLogFile(Path);
        if (File)
        {
            WriteHeader(File, "VCH");
            __try { WriteException(File, Ep); }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                fprintf(File, "\n[exception while writing crash info]\n");
            }
            fprintf(File, "\n========================================\n");
            fclose(File);
        }
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI VehLogger(EXCEPTION_POINTERS* Ep)
{
    if (!Ep || !Ep->ExceptionRecord)
        return EXCEPTION_CONTINUE_SEARCH;

    const DWORD Code = Ep->ExceptionRecord->ExceptionCode;
    if (Code != EXCEPTION_ACCESS_VIOLATION   &&
        Code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        Code != EXCEPTION_INT_DIVIDE_BY_ZERO  &&
        Code != EXCEPTION_STACK_OVERFLOW      &&
        Code != 0xC0000409)
        return EXCEPTION_CONTINUE_SEARCH;

    const uintptr_t ExcAddr = reinterpret_cast<uintptr_t>(Ep->ExceptionRecord->ExceptionAddress);
    if (ExcAddr >= 0xFFFFFFFFFFFF0000ULL)
        return EXCEPTION_CONTINUE_SEARCH;

    if (InterlockedIncrement(&g_VehCount) > 25)
        return EXCEPTION_CONTINUE_SEARCH;

    EnsureVehLock();
    EnterCriticalSection(&g_VehLock);

    wchar_t Path[MAX_PATH]{};
    BuildLogPath(Path, MAX_PATH, L"Veh", true);

    if (Path[0] != L'\0')
    {
        FILE* File = OpenLogFile(Path, true);
        if (File)
        {
            char Addr[512]{};
            GetModuleName(ExcAddr, Addr, sizeof(Addr));
            fprintf(File, "\n==== exception tid=%lu code=0x%08lX flags=0x%08lX addr=%s ====\n",
                GetCurrentThreadId(), Code, Ep->ExceptionRecord->ExceptionFlags, Addr);
            if (Code != EXCEPTION_STACK_OVERFLOW)
                WriteException(File, Ep);
            fclose(File);
        }
    }

    LeaveCriticalSection(&g_VehLock);
    return EXCEPTION_CONTINUE_SEARCH;
}

void TerminateHandler()
{
    WriteCrashNote("std::terminate");
    std::abort();
}

void AbortHandler(int)
{
    WriteCrashNote("SIGABRT");
}
}

void Initialize()
{
    std::set_terminate(TerminateHandler);
    std::signal(SIGABRT, AbortHandler);
    AddVectoredExceptionHandler(1, VehLogger);
    AddVectoredContinueHandler(1, ContinueHandler);
    SetUnhandledExceptionFilter(Handler);
}
}
