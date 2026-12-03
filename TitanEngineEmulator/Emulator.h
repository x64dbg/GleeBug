#include <GleeBug/Debugger.h>
#include <GleeBug/Static.Pe.h>
#include <GleeBug/Static.BufferFile.h>
#include <GleeBug/Debugger.Thread.Registers.h>
#include <GleeBug/stringutils.h>
#include "TitanEngine.h"
#include "FileMap.h"
#include "PEB.h"
#include "Global.Engine.Context.h"
#include "Hider.h"
#include <TlHelp32.h>

// Related to floating x87 registers
#define GetSTInTOPStackFromStatusWord(StatusWord) ((StatusWord & 0x3800) >> 11)
#define Getx87r0PositionInRegisterArea(STInTopStack) ((8 - STInTopStack) % 8)
#define Calculatex87registerPositionInRegisterArea(x87r0_position, index) (((x87r0_position + index) % 8))
#define GetRegisterAreaOf87register(register_area, x87r0_position, index) (((char *) register_area) + 10 * Calculatex87registerPositionInRegisterArea(x87r0_position, index) )
#define GetSTValueFromIndex(x87r0_position, index) ((x87r0_position + index) % 8)

using namespace GleeBug;

class Emulator : public Debugger
{
public:
    HINSTANCE engineHandle;

    //Debugger
    PROCESS_INFORMATION* InitDebugW(const wchar_t* szFileName, const wchar_t* szCommandLine, const wchar_t* szCurrentFolder)
    {
        cancelPause();
        mCbATTACHBREAKPOINT = nullptr;
        if(!Init(szFileName, szCommandLine, szCurrentFolder))
            return nullptr;
        return &mMainProcess;
    }

    PROCESS_INFORMATION* InitDLLDebugW(const wchar_t* szFileName, bool /* ReserveModuleBase = false */, const wchar_t* szCommandLine, const wchar_t* szCurrentFolder, LPVOID /*EntryCallBack = 0 */)
    {
        wcscpy_s(szDebuggeeName, szFileName);
        if(TryExtractDllLoader())
        {
            mCbATTACHBREAKPOINT = nullptr;
            if(!Init(szDebuggeeName, szCommandLine, szCurrentFolder, true, true))
                return nullptr;
            wchar_t szName[256] = L"";
            swprintf(szName, 256, L"Local\\szLibraryName%X", mMainProcess.dwProcessId);
            //TODO: close this once we actually see the DLL is loaded in the process
            HANDLE DebugDLLFileMapping = CreateFileMappingW(INVALID_HANDLE_VALUE, 0, PAGE_READWRITE, 0, 512 * sizeof(wchar_t), szName);
            if(DebugDLLFileMapping)
            {
                const size_t filemapSize = 512;
                wchar_t* szLibraryPathMapping = (wchar_t*)MapViewOfFile(DebugDLLFileMapping, FILE_MAP_ALL_ACCESS, 0, 0, filemapSize * sizeof(wchar_t));
                if(szLibraryPathMapping)
                {
                    wcscpy_s(szLibraryPathMapping, filemapSize, szFileName);
                    UnmapViewOfFile(szLibraryPathMapping);
                }
            }
            ResumeThread(mMainProcess.hThread);
            return &mMainProcess;
        }
        return nullptr;
    }

    bool StopDebug()
    {
        cancelPause();
        return Stop();
    }

    bool AttachDebugger(DWORD ProcessId, bool KillOnExit, LPVOID DebugInfo, LPVOID CallBack)
    {
        cancelPause();
        if(!Attach(ProcessId))
            return false;
        mCbATTACHBREAKPOINT = STEPCALLBACK(CallBack);
        mAttachProcessInfo = (PROCESS_INFORMATION*)DebugInfo;
        DebugLoop();
        return true;
    }

    bool DetachDebuggerEx(DWORD ProcessId)
    {
        cancelPause(true);
        Detach();
        return true;
    }

    void DebugLoop()
    {
        processFromHandleCache.clear();
        threadFromHandleCache.clear();
        Start();
    }

    void SetNextDbgContinueStatus(DWORD SetDbgCode)
    {
        this->mContinueStatus = SetDbgCode;
    }

    //Memory
    bool MemoryReadSafe(HANDLE hProcess, LPVOID lpBaseAddress, LPVOID lpBuffer, SIZE_T nSize, SIZE_T* lpNumberOfBytesRead)
    {
        auto process = processFromHandle(hProcess);
        if(!process)
        {
            // This happens when reading from a process not being debugged
            return !!ReadProcessMemory(hProcess, lpBaseAddress, lpBuffer, nSize, lpNumberOfBytesRead);
        }
        return process->MemReadSafe(ptr(lpBaseAddress), lpBuffer, nSize, (ptr*)lpNumberOfBytesRead);
    }

    bool MemoryReadUnsafe(HANDLE hProcess, LPCVOID lpBaseAddress, LPVOID lpBuffer, SIZE_T nSize, SIZE_T* lpNumberOfBytesRead)
    {
        return !!ReadProcessMemory(hProcess, lpBaseAddress, lpBuffer, nSize, lpNumberOfBytesRead);
    }

    bool MemoryWriteSafe(HANDLE hProcess, LPVOID lpBaseAddress, LPCVOID lpBuffer, SIZE_T nSize, SIZE_T* lpNumberOfBytesWritten)
    {
        auto process = processFromHandle(hProcess);
        if(!process)
        {
            // This happens when writing to a process not being debugged
            return !!WriteProcessMemory(hProcess, lpBaseAddress, lpBuffer, nSize, lpNumberOfBytesWritten);
        }
        return process->MemWriteSafe(ptr(lpBaseAddress), lpBuffer, nSize, (ptr*)lpNumberOfBytesWritten);
    }

    bool Fill(LPVOID MemoryStart, DWORD MemorySize, PBYTE FillByte)
    {
        //TODO: this is fucking inefficient
        if(!mProcess)
            return false;
        for(DWORD i = 0; i < MemorySize; i++)
        {
            if(!mProcess->MemWriteSafe(ptr(MemoryStart) + i, FillByte, 1))
                return false;
        }
        return true;
    }

    //Engine
    bool EngineCheckStructAlignment(DWORD StructureType, ULONG_PTR StructureSize) const
    {
        if(StructureType == UE_STRUCT_TITAN_ENGINE_CONTEXT)
            return StructureSize == sizeof(TITAN_ENGINE_CONTEXT_t);
        return false;
    }

    bool IsFileBeingDebugged() const
    {
        return mIsDebugging;
    }

    DEBUG_EVENT* GetDebugData()
    {
        return &mDebugEvent;
    }

    void SetCustomHandler(DWORD ExceptionId, PVOID CallBack)
    {
        switch(ExceptionId)
        {
        case UE_CH_CREATEPROCESS:
            mCbCREATEPROCESS = CUSTOMHANDLER(CallBack);
            break;
        case UE_CH_EXITPROCESS:
            mCbEXITPROCESS = CUSTOMHANDLER(CallBack);
            break;
        case UE_CH_CREATETHREAD:
            mCbCREATETHREAD = CUSTOMHANDLER(CallBack);
            break;
        case UE_CH_EXITTHREAD:
            mCbEXITTHREAD = CUSTOMHANDLER(CallBack);
            break;
        case UE_CH_SYSTEMBREAKPOINT:
            mCbSYSTEMBREAKPOINT = CUSTOMHANDLER(CallBack);
            break;
        case UE_CH_LOADDLL:
            mCbLOADDLL = CUSTOMHANDLER(CallBack);
            break;
        case UE_CH_UNLOADDLL:
            mCbUNLOADDLL = CUSTOMHANDLER(CallBack);
            break;
        case UE_CH_OUTPUTDEBUGSTRING:
            mCbOUTPUTDEBUGSTRING = CUSTOMHANDLER(CallBack);
            break;
        case UE_CH_UNHANDLEDEXCEPTION:
            mCbUNHANDLEDEXCEPTION = CUSTOMHANDLER(CallBack);
            break;
        case UE_CH_DEBUGEVENT:
            mCbDEBUGEVENT = CUSTOMHANDLER(CallBack);
            break;
        default:
            break;
        }
    }

    bool RequestPause(TitanPausePolicy MaximumPolicy, TITANCBPAUSE PauseCallback)
    {
        if(MaximumPolicy < UE_PAUSE_POLICY_NONINVASIVE || MaximumPolicy > UE_PAUSE_POLICY_AGGRESSIVE ||
           !PauseCallback || !mProcess || !mMainProcess.hProcess)
        {
            SetLastError(ERROR_INVALID_PARAMETER);
            return false;
        }

        bool escalate = false;
        ULONGLONG pauseGeneration = 0;
        {
            std::lock_guard<std::mutex> lock(mPauseMutex);
            if(mPauseCallback)
            {
                escalate = MaximumPolicy == UE_PAUSE_POLICY_AGGRESSIVE && !mPauseBreakInExpected &&
                           GetTickCount64() - mPauseRequestTime >= 2000;
                if(!escalate)
                    return true;
            }
            else
            {
                if(MaximumPolicy == UE_PAUSE_POLICY_NONINVASIVE)
                {
                    SetLastError(ERROR_NOT_SUPPORTED);
                    return false;
                }
                mPauseCallback = PauseCallback;
                mPauseRequestTime = GetTickCount64();
                mPauseBreakpointAddress = 0;
                pauseGeneration = ++mPauseGeneration;
            }
        }
        if(escalate)
        {
            requestPauseBreakIn(); // The current-IP request remains pending on failure.
            return true;
        }

        auto currentThread = mThread;
        auto thread = (mAttachedToProcess || !currentThread) ? mMainProcess.hThread : currentThread->hThread;
        auto threadId = (mAttachedToProcess || !currentThread) ? mMainProcess.dwThreadId : currentThread->dwThreadId;
        if(!thread)
        {
            if(MaximumPolicy == UE_PAUSE_POLICY_AGGRESSIVE && requestPauseBreakIn())
                return true;
            cancelPause();
            SetLastError(ERROR_INVALID_HANDLE);
            return false;
        }
        auto previousSuspendCount = SuspendThread(thread);
        if(previousSuspendCount != 0)
        {
            if(previousSuspendCount != (DWORD)-1)
                ResumeThread(thread);
            if(MaximumPolicy == UE_PAUSE_POLICY_AGGRESSIVE && requestPauseBreakIn())
                return true;
            cancelPause();
            SetLastError(ERROR_BUSY);
            return false;
        }

        CONTEXT context = {};
        context.ContextFlags = CONTEXT_CONTROL;
        bool armed = GetThreadContext(thread, &context) != FALSE;
#ifdef _WIN64
        auto cip = (ULONG_PTR)context.Rip;
#else
        auto cip = (ULONG_PTR)context.Eip;
#endif
        if(armed)
        {
            armed = mProcess->SetBreakpoint(cip, [this, cip](const BreakpointInfo &)
            {
                completePause(cip);
            }, true);
        }
        if(armed)
        {
            recordPauseBreakpoint(pauseGeneration, cip);
            PostThreadMessageW(threadId, WM_NULL, 0, 0);
        }
        auto resumed = ResumeThread(thread) != (DWORD)-1;
        if(armed && resumed)
            return true;
        if(armed)
            clearPauseBreakpoint(pauseGeneration, cip);
        if(MaximumPolicy == UE_PAUSE_POLICY_AGGRESSIVE && requestPauseBreakIn())
            return true;
        cancelPause();
        return false;
    }

    void CancelPause()
    {
        cancelPause(true, false);
    }

    void SetEngineVariable(DWORD VariableId, bool VariableSet)
    {
        switch(VariableId)
        {
        case UE_ENGINE_SET_DEBUG_PRIVILEGE:
            mSetDebugPrivilege = VariableSet;
            break;
        case UE_ENGINE_SAFE_STEP:
            mSafeStep = VariableSet;
            break;
        case UE_ENGINE_DISABLE_ASLR:
            mDisableAslr = VariableSet;
            break;
        case UE_ENGINE_NO_CONSOLE_WINDOW:
            mNoConsoleWindow = VariableSet;
            break;
        case UE_ENGINE_WOW64_SINGLE_STEP_WORKAROUND:
            mWow64SingleStepWorkaround = VariableSet;
            break;
        }
    }

    //Misc
    void* GetPEBLocation(HANDLE hProcess)
    {
        return GetPEBLocation_(hProcess);
    }

    void* GetPEBLocation64(HANDLE hProcess)
    {
        void* PebAddress = 0;
#ifndef _WIN64
        if(isThisProcessWow64())
        {
            typedef NTSTATUS(WINAPI * t_NtWow64QueryInformationProcess64)(HANDLE ProcessHandle, PROCESSINFOCLASS ProcessInformationClass, PVOID ProcessInformation, ULONG ProcessInformationLength, PULONG ReturnLength);
            static auto _NtWow64QueryInformationProcess64 = (t_NtWow64QueryInformationProcess64)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtWow64QueryInformationProcess64");
            if(_NtWow64QueryInformationProcess64)
            {
                struct PROCESS_BASIC_INFORMATION64
                {
                    DWORD ExitStatus;
                    DWORD64 PebBaseAddress;
                    DWORD64 AffinityMask;
                    DWORD BasePriority;
                    DWORD64 UniqueProcessId;
                    DWORD64 InheritedFromUniqueProcessId;
                } myProcessBasicInformation[5];

                ULONG RequiredLen = 0;

                if(_NtWow64QueryInformationProcess64(hProcess, ProcessBasicInformation, myProcessBasicInformation, sizeof(PROCESS_BASIC_INFORMATION64), &RequiredLen) == 0)
                {
                    PebAddress = (void*)myProcessBasicInformation->PebBaseAddress;
                }
                else
                {
                    if(_NtWow64QueryInformationProcess64(hProcess, ProcessBasicInformation, myProcessBasicInformation, RequiredLen, &RequiredLen) == 0)
                    {
                        PebAddress = (void*)myProcessBasicInformation->PebBaseAddress;
                    }
                }
            }
        }
#endif //_WIN64
        return PebAddress;

    }

    static bool getThreadInfo(HANDLE hThread, THREAD_BASIC_INFORMATION & tbi)
    {
        ULONG RequiredLen = 0;
        THREAD_BASIC_INFORMATION myThreadBasicInformation[5] = { 0 };
        if(NtQueryInformationThread(hThread, ThreadBasicInformation, myThreadBasicInformation, sizeof(THREAD_BASIC_INFORMATION), &RequiredLen) == 0)
        {
            tbi = myThreadBasicInformation[0];
            return true;
        }
        else
        {
            if(NtQueryInformationThread(hThread, ThreadBasicInformation, myThreadBasicInformation, RequiredLen, &RequiredLen) == 0)
            {
                tbi = myThreadBasicInformation[0];
                return true;
            }
        }
        return false;
    }

    void* GetTEBLocation(HANDLE hThread)
    {
        THREAD_BASIC_INFORMATION tbi;
        return getThreadInfo(hThread, tbi) ? tbi.TebBaseAddress : nullptr;
    }

    bool HideDebugger(HANDLE hProcess, DWORD PatchAPILevel)
    {
        return FixPebInProcess(hProcess);
    }

    HANDLE TitanOpenProcess(DWORD dwDesiredAccess, bool bInheritHandle, DWORD dwProcessId)
    {
        if(mSetDebugPrivilege)
            setDebugPrivilege(GetCurrentProcess(), true);
        HANDLE hProcess = OpenProcess(dwDesiredAccess, bInheritHandle, dwProcessId);
        DWORD dwLastError = GetLastError();
        if(mSetDebugPrivilege)
            setDebugPrivilege(GetCurrentProcess(), false);
        SetLastError(dwLastError);
        return hProcess;
    }

    HANDLE TitanOpenThread(DWORD dwDesiredAccess, bool bInheritHandle, DWORD dwThreadId)
    {
        if(mSetDebugPrivilege)
            setDebugPrivilege(GetCurrentProcess(), true);
        HANDLE hThread = OpenThread(dwDesiredAccess, bInheritHandle, dwThreadId);
        DWORD dwLastError = GetLastError();
        if(mSetDebugPrivilege)
            setDebugPrivilege(GetCurrentProcess(), false);
        SetLastError(dwLastError);
        return hThread;
    }

    PROCESS_INFORMATION* TitanGetProcessInformation()
    {
        return &mMainProcess;
    }

    ULONG_PTR GetDebuggedFileBaseAddress()
    {
        auto itr = mProcesses.find(mMainProcess.dwProcessId);
        if(itr != mProcesses.end())
            return (ULONG_PTR)itr->second->createProcessInfo.lpBaseOfImage;
        return 0;
    }

    //Stepping
    void StepOver(LPVOID CallBack)
    {
        if(!mProcess || !CallBack)
            return;
        mProcess->StepOver(STEPCALLBACK(CallBack));
    }

    void StepInto(LPVOID CallBack)
    {
        if(!mThread || !mProcess || !CallBack)
            return;
#ifndef _WIN64
        if(mWow64SingleStepWorkaround)
        {
            unsigned char data[7] = {};
            auto cip = GetContextDataEx(mThread->hThread, UE_CIP);
            if(mProcess->MemReadSafe(cip, data, sizeof(data), nullptr) &&
                    data[0] == 0xEA && data[5] == 0x33 && data[6] == 0x00)
            {
                ULONG_PTR returnAddress = 0;
                auto csp = GetContextDataEx(mThread->hThread, UE_CSP);
                if(mProcess->MemReadSafe(csp, &returnAddress, sizeof(returnAddress), nullptr) &&
                        SetBPX(returnAddress, UE_SINGLESHOOT, CallBack))
                    return;
            }
        }
#endif
        mThread->StepInto(STEPCALLBACK(CallBack));
    }

    struct ThreadSuspender
    {
        ThreadSuspender(HANDLE hThread, bool running)
            : hThread(running ? hThread : nullptr)
        {
            if(this->hThread)
                SuspendThread(this->hThread);
        }

        ThreadSuspender(const ThreadSuspender &) = delete;
        ThreadSuspender(const ThreadSuspender &&) = delete;

        ~ThreadSuspender()
        {
            if(this->hThread)
                ResumeThread(this->hThread);
        }

        HANDLE hThread;
    };

    //Registers
    ULONG_PTR GetContextDataEx(HANDLE hActiveThread, DWORD IndexOfRegister)
    {
        if(!hActiveThread)
            return 0;

        ThreadSuspender suspender(hActiveThread, mIsRunning);
        auto r = registerFromDword(IndexOfRegister);
        if(r == Registers::R::Invalid)
            __debugbreak();
        return Registers(hActiveThread).Get(r);
    }

    bool SetContextDataEx(HANDLE hActiveThread, DWORD IndexOfRegister, ULONG_PTR NewRegisterValue)
    {
        if(!hActiveThread)
            return 0;

        ThreadSuspender suspender(hActiveThread, mIsRunning);

        auto r = registerFromDword(IndexOfRegister);
        if(r != Registers::R::Invalid)
        {
            Registers(hActiveThread).Set(r, NewRegisterValue);
            return true;
        }

        TITAN_ENGINE_CONTEXT_t titcontext;
        if(!_GetFullContextDataEx(hActiveThread, &titcontext, IndexOfRegister >= UE_MXCSR))
            return false;

        bool avx_priority = false;
        switch(IndexOfRegister)
        {
        case UE_X87_STATUSWORD:
        {
            titcontext.x87fpu.StatusWord = WORD(NewRegisterValue);
            break;
        }

        case UE_X87_CONTROLWORD:
        {
            titcontext.x87fpu.ControlWord = WORD(NewRegisterValue);
            break;
        }

        case UE_X87_TAGWORD:
        {
            titcontext.x87fpu.TagWord = WORD(NewRegisterValue);
            break;
        }

        case UE_MXCSR:
        {
            titcontext.MxCsr = DWORD(NewRegisterValue);
            break;
        }

        case UE_XMM0:
        case UE_XMM1:
        case UE_XMM2:
        case UE_XMM3:
        case UE_XMM4:
        case UE_XMM5:
        case UE_XMM6:
        case UE_XMM7:
#ifdef _WIN64
        case UE_XMM8:
        case UE_XMM9:
        case UE_XMM10:
        case UE_XMM11:
        case UE_XMM12:
        case UE_XMM13:
        case UE_XMM14:
        case UE_XMM15:
#endif //_WIN64
        {
            memcpy(&(titcontext.XmmRegisters[IndexOfRegister - UE_XMM0]), (void*)NewRegisterValue, 16);
            break;
        }

        case UE_MMX0:
        case UE_MMX1:
        case UE_MMX2:
        case UE_MMX3:
        case UE_MMX4:
        case UE_MMX5:
        case UE_MMX6:
        case UE_MMX7:
        {
            int STInTopStack = GetSTInTOPStackFromStatusWord(titcontext.x87fpu.StatusWord);
            DWORD x87r0_position = Getx87r0PositionInRegisterArea(STInTopStack);

            memcpy(((uint64_t*)GetRegisterAreaOf87register(titcontext.RegisterArea, x87r0_position, IndexOfRegister - UE_MMX0)), (char*)NewRegisterValue, 8);
            break;
        }

        case UE_x87_r0:
        case UE_x87_r1:
        case UE_x87_r2:
        case UE_x87_r3:
        case UE_x87_r4:
        case UE_x87_r5:
        case UE_x87_r6:
        case UE_x87_r7:
        {
            int STInTopStack = GetSTInTOPStackFromStatusWord(titcontext.x87fpu.StatusWord);
            DWORD x87r0_position = Getx87r0PositionInRegisterArea(STInTopStack);

            memcpy(((uint64_t*)GetRegisterAreaOf87register(titcontext.RegisterArea, x87r0_position, IndexOfRegister - UE_x87_r0)), (void*)NewRegisterValue, 10);
            break;
        }

        case UE_YMM0:
        case UE_YMM1:
        case UE_YMM2:
        case UE_YMM3:
        case UE_YMM4:
        case UE_YMM5:
        case UE_YMM6:
        case UE_YMM7:
#ifdef _WIN64
        case UE_YMM8:
        case UE_YMM9:
        case UE_YMM10:
        case UE_YMM11:
        case UE_YMM12:
        case UE_YMM13:
        case UE_YMM14:
        case UE_YMM15:
#endif //_WIN64
        {
            avx_priority = true;
            memcpy(&titcontext.YmmRegisters[IndexOfRegister - UE_YMM0], (void*)NewRegisterValue, 32);
            break;
        }

        default:
            __debugbreak();
        }

        return _SetFullContextDataEx(hActiveThread, &titcontext, avx_priority);
    }

    bool SetFullContextDataEx(HANDLE hActiveThread, TITAN_ENGINE_CONTEXT_t* titcontext)
    {
        ThreadSuspender suspender(hActiveThread, mIsRunning);
        return _SetFullContextDataEx(hActiveThread, titcontext, false);
    }

    bool GetFullContextDataEx(HANDLE hActiveThread, TITAN_ENGINE_CONTEXT_t* titcontext)
    {
        ThreadSuspender suspender(hActiveThread, mIsRunning);
        return _GetFullContextDataEx(hActiveThread, titcontext, true);
    }

    void GetMMXRegisters(uint64_t mmx[8], TITAN_ENGINE_CONTEXT_t* titcontext)
    {
        int STInTopStack = GetSTInTOPStackFromStatusWord(titcontext->x87fpu.StatusWord);
        DWORD x87r0_position = Getx87r0PositionInRegisterArea(STInTopStack);
        int i;

        for(i = 0; i < 8; i++)
            mmx[i] = *((uint64_t*)GetRegisterAreaOf87register(titcontext->RegisterArea, x87r0_position, i));
    }

    void Getx87FPURegisters(x87FPURegister_t x87FPURegisters[8], TITAN_ENGINE_CONTEXT_t* titcontext)
    {
        /*
        GET Actual TOP register from StatusWord to order the FPUx87registers like in the FPU internal order.
        The TOP field (bits 13-11) is where the FPU keeps track of which of its 80-bit registers is at the TOP.
        The register number for the FPU's internal numbering system of the 80-bit registers would be displayed in that field.
        When the programmer specifies one of the FPU 80-bit registers ST(x) in an instruction, the FPU adds (modulo 8) the ST number
        supplied to the value in this TOP field to determine in which of its registers the required data is located.
        */

        int STInTopStack = GetSTInTOPStackFromStatusWord(titcontext->x87fpu.StatusWord);
        DWORD x87r0_position = Getx87r0PositionInRegisterArea(STInTopStack);

        for(int i = 0; i < 8; i++)
        {
            memcpy(x87FPURegisters[i].data, GetRegisterAreaOf87register(titcontext->RegisterArea, x87r0_position, i), 10);
            x87FPURegisters[i].st_value = GetSTValueFromIndex(x87r0_position, i);
            x87FPURegisters[i].tag = (int)((titcontext->x87fpu.TagWord >> (i * 2)) & 0x3);
        }
    }

    struct MappedPe
    {
        FileMap<unsigned char>* file;
        BufferFile* buffer;
        Pe* pe;
    };

    std::unordered_map<ULONG_PTR, MappedPe> mappedFiles;

    //PE
    bool StaticFileLoad(const char* szFileName, DWORD DesiredAccess, bool SimulateLoad, LPHANDLE FileHandle, LPDWORD LoadedSize, LPHANDLE FileMap, PULONG_PTR FileMapVA)
    {
        return StaticFileLoadW(Utf8ToUtf16(szFileName).c_str(), DesiredAccess, SimulateLoad, FileHandle, LoadedSize, FileMap, FileMapVA);
    }

    bool StaticFileLoadW(const wchar_t* szFileName, DWORD DesiredAccess, bool SimulateLoad, LPHANDLE FileHandle, LPDWORD LoadedSize, LPHANDLE FileMap, PULONG_PTR FileMapVA)
    {
        auto file = new ::FileMap<unsigned char>;
        if(!file->Map(szFileName, DesiredAccess == UE_ACCESS_ALL))
            __debugbreak(); //return false;
        *FileHandle = file->hFile;
        *LoadedSize = file->size;
        *FileMap = file->hMap;
        *FileMapVA = ULONG_PTR(file->data);
        MappedPe mappedPe;
        mappedPe.file = std::move(file);
        mappedPe.buffer = new BufferFile(mappedPe.file->data, mappedPe.file->size);
        mappedPe.pe = new Pe(*mappedPe.buffer);
        if(mappedPe.pe->Parse(true) != Pe::ErrorOk)
            __debugbreak();
        mappedFiles.insert({ *FileMapVA, mappedPe });
        return true;
    }

    bool StaticFileUnloadW(const wchar_t* szFileName, bool CommitChanges, HANDLE FileHandle, DWORD LoadedSize, HANDLE FileMap, ULONG_PTR FileMapVA)
    {
        auto found = mappedFiles.find(FileMapVA);
        if(found == mappedFiles.end())
            __debugbreak(); //return false;
        delete found->second.pe;
        delete found->second.buffer;
        delete found->second.file;
        mappedFiles.erase(found);
        return true;
    }
    ////
    ///
    // ConvertFileOffsetToVA   -   converts FileOffset to a virtual addresses
    //                              checks if PE file is valid and if memory is accessible
    // Returns: converted VA
    //          or NULL if conversion has failed.
    //
    ULONG_PTR ConvertFileOffsetToVA(
        ULONG_PTR FileMapVA,        // [in] Pointer to the mapped file content. It's either StaticFileLoad function or Windows API for file mapping.
        ULONG_PTR AddressToConvert, // [in] physical address/file offset
        bool ReturnType             // [in] if true: add the FileMapVA to the return value
    )
    {
        auto found = mappedFiles.find(FileMapVA);
        if(found == mappedFiles.end())
            __debugbreak(); //return 0;

        if(!found->second.pe->IsValidPe())
            __debugbreak(); //return 0;

        if(AddressToConvert < FileMapVA)
            __debugbreak();

        // convert:  FileOffset -> VA
        auto offset =   found->second.pe->ConvertOffsetToRva(
                            uint32(AddressToConvert - FileMapVA)
                        );

        if(offset == INVALID_VALUE)
            return 0;
        else
            return ReturnType ? FileMapVA + offset : offset;
    }

    ////
    ///
    // ConvertVAtoFileOffset    -   converts virtual addresses to its physical counterpart.
    //
    // Returns: converted physical address
    //          or NULL if conversion has failed.
    //
    ULONG_PTR ConvertVAtoFileOffset(
        ULONG_PTR FileMapVA,        // [in] Pointer to the mapped file content. It's either StaticFileLoad function or Windows API for file mapping.
        ULONG_PTR AddressToConvert, // [in] Virtual address to convert to a physical address.
        bool ReturnType             // [in] if true: add the FileMapVA to the return value
    )
    {
        return ConvertVAtoFileOffsetEx(
                   FileMapVA, 0, 0,
                   AddressToConvert, false, ReturnType);
    }

    ////
    ///
    // ConvertVAtoFileOffsetEx  -   converts virtual addresses to its physical counterpart.
    //                              checks if PE file is valid and if memory is accessible
    // Returns: converted physical address
    //          or NULL if conversion has failed.
    //
    ULONG_PTR ConvertVAtoFileOffsetEx(
        ULONG_PTR FileMapVA,        // [in] Pointer to the mapped file content. It's either StaticFileLoad function or Windows API for file mapping.
        DWORD FileSize,             // [in] Size of the mapped file.
        ULONG_PTR ImageBase,        // [in] ImageBase of the mapped file
        ULONG_PTR AddressToConvert, // [in] Virtual address to convert to a physical address.
        bool AddressIsRVA,          // [in] true => AddressToConvert is relative virtual address
        bool ReturnType             // [in] if true: add the FileMapVA to the return value
    )
    {
        auto found = mappedFiles.find(FileMapVA);
        if(found == mappedFiles.end())
            __debugbreak(); //return 0;

        if(!found->second.pe->IsValidPe())
            __debugbreak(); //return 0;

        // Convert to RVA if needed
        auto RVA_ToConvert = AddressIsRVA ?
                             AddressToConvert :
                             AddressToConvert - ImageBase;

        // convert:  VA -> FileOffset
        auto offset =   found->second.pe->ConvertRvaToOffset(
                            uint32(RVA_ToConvert)
                        );

        if(offset == INVALID_VALUE)
            return 0;
        else
            return ReturnType ? FileMapVA + offset : offset;
    }

    template<typename T>
    ULONG_PTR GetPE32DataW_impl(const Region<T> & headers, DWORD WhichSection, DWORD WhichData, const std::vector<Section> & sections)
    {
        switch(WhichData)
        {
        case UE_PE_OFFSET:
            return headers.Offset();
        case UE_IMPORTTABLEADDRESS:
            return headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
        case UE_IMPORTTABLESIZE:
            return headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].Size;
        case UE_EXPORTTABLEADDRESS:
            return headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
        case UE_EXPORTTABLESIZE:
            return headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size;
        case UE_CHARACTERISTICS:
            return headers->FileHeader.Characteristics;
        case UE_DLLCHARACTERISTICS:
            return headers->OptionalHeader.DllCharacteristics;
        case UE_OEP:
            return headers->OptionalHeader.AddressOfEntryPoint;
        case UE_SECTIONNUMBER:
            return sections.size();
        case UE_SECTIONVIRTUALOFFSET: //WhichSection: IMAGE_DIRECTORY_ENTRY_EXCEPTION
            return WhichSection < sections.size() ? sections.at(WhichSection).GetHeader().VirtualAddress : 0;
        case UE_SECTIONVIRTUALSIZE: //WhichSection: IMAGE_DIRECTORY_ENTRY_EXCEPTION
            return WhichSection < sections.size() ? sections.at(WhichSection).GetHeader().Misc.VirtualSize : 0;
        case UE_SECTIONNAME:
            return WhichSection < sections.size() ? ULONG_PTR(&sections.at(WhichSection).GetHeader().Name[0]) : 0;
        case UE_IMAGEBASE:
            return (ULONG_PTR)headers->OptionalHeader.ImageBase;
        case UE_SIZEOFIMAGE:
            return headers->OptionalHeader.SizeOfImage;
        case UE_RELOCATIONTABLEADDRESS:
            return headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].VirtualAddress;
        case UE_RELOCATIONTABLESIZE:
            return headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].Size;
        case UE_TLSTABLEADDRESS:
            return headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS].VirtualAddress;
        case UE_TLSTABLESIZE:
            return headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS].Size;
        case UE_TIMEDATESTAMP:
            return headers->FileHeader.TimeDateStamp;
        case UE_CHECKSUM:
            return headers->OptionalHeader.CheckSum;
        case UE_SUBSYSTEM:
            return headers->OptionalHeader.Subsystem;
        case UE_NUMBEROFRVAANDSIZES:
            return headers->OptionalHeader.NumberOfRvaAndSizes;
        default:
            __debugbreak();
        }
        return 0;
    }

    ULONG_PTR GetPE32DataFromMappedFile(ULONG_PTR FileMapVA, DWORD WhichSection, DWORD WhichData)
    {
        auto found = mappedFiles.find(FileMapVA);
        if(found == mappedFiles.end())
            __debugbreak(); //return 0;
        if(!found->second.pe->IsValidPe())
            __debugbreak(); //return 0;
        auto sections = found->second.pe->GetSections();
        return found->second.pe->IsPe64()
               ? GetPE32DataW_impl(found->second.pe->GetNtHeaders64(), WhichSection, WhichData, sections)
               : GetPE32DataW_impl(found->second.pe->GetNtHeaders32(), WhichSection, WhichData, sections);
    }

    ULONG_PTR GetPE32Data(const char* szFileName, DWORD WhichSection, DWORD WhichData)
    {
        return GetPE32DataW(Utf8ToUtf16(szFileName).c_str(), WhichSection, WhichData);
    }

    ULONG_PTR GetPE32DataW(const wchar_t* szFileName, DWORD WhichSection, DWORD WhichData)
    {
        FileMap<unsigned char> file;
        if(!file.Map(szFileName))
            __debugbreak(); //return 0;
        BufferFile buf(file.data, file.size);
        Pe pe(buf);
        if(pe.Parse(true) != Pe::ErrorOk)
            __debugbreak(); //return 0;
        if(!pe.IsValidPe())
            __debugbreak(); //return 0;
        auto sections = pe.GetSections();
        return pe.IsPe64()
               ? GetPE32DataW_impl(pe.GetNtHeaders64(), WhichSection, WhichData, sections)
               : GetPE32DataW_impl(pe.GetNtHeaders32(), WhichSection, WhichData, sections);
    }

    bool IsFileDLLW(const wchar_t* szFileName, ULONG_PTR FileMapVA)
    {
        return (GetPE32DataW(szFileName, NULL, UE_CHARACTERISTICS) & IMAGE_FILE_DLL) == IMAGE_FILE_DLL;
    }

    //Software Breakpoints
    bool SetBPX(ULONG_PTR bpxAddress, DWORD bpxType, LPVOID bpxCallBack)
    {
        if(!mProcess)
            return false;
        return mProcess->SetBreakpoint(bpxAddress, [bpxCallBack](const BreakpointInfo &)
        {
            (BPCALLBACK(bpxCallBack))();
        }, (bpxType & UE_SINGLESHOOT) == UE_SINGLESHOOT);
    }

    bool DeleteBPX(ULONG_PTR bpxAddress)
    {
        if(!mProcess)
            return false;
        return mProcess->DeleteBreakpoint(bpxAddress);
    }

    bool IsBPXEnabled(ULONG_PTR bpxAddress)
    {
        std::lock_guard<std::recursive_mutex> lock(mProcess->breakpointMutex);
        return (mProcess->MemIsValidPtr(bpxAddress) &&
                mProcess->breakpoints.find({ BreakpointType::Software, bpxAddress }) != mProcess->breakpoints.end());
    }

    void SetBPXOptions(long DefaultBreakPointType)
    {
    }

    //Memory Breakpoints
    bool SetMemoryBPXEx(ULONG_PTR MemoryStart, SIZE_T SizeOfMemory, DWORD BreakPointType, bool RestoreOnHit, LPVOID bpxCallBack)
    {
        if(!mProcess)
            return false;
        return mProcess->SetMemoryBreakpoint(ptr(MemoryStart), ptr(SizeOfMemory), [bpxCallBack](const BreakpointInfo & info)
        {
            (MEMBPCALLBACK(bpxCallBack))((const void*)info.address);
        }, memtypeFromTitan(BreakPointType), !RestoreOnHit);
    }

    bool RemoveMemoryBPX(ULONG_PTR MemoryStart, SIZE_T SizeOfMemory)
    {
        if(!mProcess)
            return false;
        return mProcess->DeleteMemoryBreakpoint(ptr(MemoryStart));
    }

    //Hardware Breakpoints
    bool SetHardwareBreakPoint(ULONG_PTR bpxAddress, DWORD IndexOfRegister, DWORD bpxType, DWORD bpxSize, LPVOID bpxCallBack)
    {
        if(!mProcess)
            return false;
        //convert from UE_DRx (11-14) to slot index (0-3)
        auto slot = (HardwareSlot)(IndexOfRegister - UE_DR0);
        if((DWORD)slot > 3)
            return false;
        auto running = mIsRunning;
        if(running)
        {
            for(auto & thread : mProcess->threads)
                thread.second->Suspend();
        }
        if(!mProcess->SetHardwareBreakpoint(bpxAddress,
                                            slot, [bpxCallBack](const BreakpointInfo & info)
    {
        (HWBPCALLBACK(bpxCallBack))((const void*)info.address);
        }, hwtypeFromTitan(bpxType), hwsizeFromTitan(bpxSize)))
        return false;
        if(running)
        {
            for(auto & thread : mProcess->threads)
                thread.second->Resume();
        }
        return true;
    }

    bool DeleteHardwareBreakPoint(DWORD IndexOfRegister)
    {
        //convert from UE_DRx (11-14) to slot index (0-3)
        auto slot = IndexOfRegister - UE_DR0;
        if(!mProcess || slot > 3)
            return false;
        ptr address;
        {
            std::lock_guard<std::recursive_mutex> lock(mProcess->breakpointMutex);
            address = mProcess->hardwareBreakpoints[slot].address;
        }
        return mProcess->DeleteHardwareBreakpoint(address);
    }

    bool GetUnusedHardwareBreakPointRegister(LPDWORD RegisterIndex)
    {
        if(!mProcess || !RegisterIndex)
            return false;
        HardwareSlot slot;
        bool result = mProcess->GetFreeHardwareBreakpointSlot(slot);
        if(result)
            *RegisterIndex = UE_DR0 + (DWORD)slot;  //UE_DR0-UE_DR3 (11-14), not 0-3
        return result;
    }

    //Generic Breakpoints
    bool RemoveAllBreakPoints(DWORD RemoveOption)
    {
        for(auto & it : mProcesses)
        {
            BreakpointMap breakpoints;
            {
                std::lock_guard<std::recursive_mutex> lock(it.second->breakpointMutex);
                breakpoints = it.second->breakpoints;
            }
            for(const auto & jt : breakpoints)
                it.second->DeleteGenericBreakpoint(jt.second);
        }
        return false;
    }

protected:
    void cbCreateProcessEvent(const CREATE_PROCESS_DEBUG_INFO & createProcess, const Process & process) override
    {
        if(mCbCREATEPROCESS)
            mCbCREATEPROCESS(&createProcess);
    }

    void cbExitProcessEvent(const EXIT_PROCESS_DEBUG_INFO & exitProcess, const Process & process) override
    {
        if(mCbEXITPROCESS)
            mCbEXITPROCESS(&exitProcess);
    }

    void cbCreateThreadEvent(const CREATE_THREAD_DEBUG_INFO & createThread, const Thread & thread) override
    {
        {
            std::lock_guard<std::mutex> lock(mPauseMutex);
            if(mPauseBreakInExpected && mPauseBreakInStart &&
                    (ULONG_PTR)createThread.lpStartAddress == mPauseBreakInStart)
                mPauseBreakInThreadId = thread.dwThreadId;
        }
        if(mCbCREATETHREAD)
            mCbCREATETHREAD(&createThread);
    }

    void cbExitThreadEvent(const EXIT_THREAD_DEBUG_INFO & exitThread, const Thread & thread) override
    {
        if(mCbEXITTHREAD)
            mCbEXITTHREAD(&exitThread);
    }

    void cbLoadDllEvent(const LOAD_DLL_DEBUG_INFO & loadDll) override
    {
        if(mCbLOADDLL)
            mCbLOADDLL(&loadDll);
    }

    void cbUnloadDllEvent(const UNLOAD_DLL_DEBUG_INFO & unloadDll) override
    {
        if(mCbUNLOADDLL)
            mCbUNLOADDLL(&unloadDll);
    }

    void cbExceptionEvent(const EXCEPTION_DEBUG_INFO & exceptionInfo) override
    {
        bool pauseBreakIn = false;
        {
            std::lock_guard<std::mutex> lock(mPauseMutex);
            pauseBreakIn = mPauseBreakInExpected && mThread && mPauseBreakInThreadId &&
                           mThread->dwThreadId == mPauseBreakInThreadId &&
                           (exceptionInfo.ExceptionRecord.ExceptionCode == STATUS_BREAKPOINT ||
                            exceptionInfo.ExceptionRecord.ExceptionCode == STATUS_WX86_BREAKPOINT);
        }
        if(pauseBreakIn)
        {
            mContinueStatus = DBG_CONTINUE;
            completePause();
        }
    }

    void cbUnhandledException(const EXCEPTION_RECORD & exceptionRecord, bool firstChance) override
    {
        if(mCbUNHANDLEDEXCEPTION)
            mCbUNHANDLEDEXCEPTION(&mDebugEvent.u.Exception);
    }

    void cbDebugStringEvent(const OUTPUT_DEBUG_STRING_INFO & debugString) override
    {
        if(mCbOUTPUTDEBUGSTRING)
            mCbOUTPUTDEBUGSTRING(&debugString);
    }

    void cbPreDebugEvent(const DEBUG_EVENT & debugEvent) override
    {
        if(mCbDEBUGEVENT)
            mCbDEBUGEVENT(&debugEvent);
    }

    void cbAttachBreakpoint() override
    {
        if(mCbATTACHBREAKPOINT)
        {
            if(mAttachProcessInfo)
                *mAttachProcessInfo = mMainProcess;
            mCbATTACHBREAKPOINT();
        }
    }

    void cbSystemBreakpoint() override
    {
        if(mCbSYSTEMBREAKPOINT)
            mCbSYSTEMBREAKPOINT(&mDebugEvent.u.Exception);
    }

private: //functions
    ULONG_PTR pauseBreakInStartAddress()
    {
        auto localNtdll = GetModuleHandleW(L"ntdll.dll");
        auto localStart = localNtdll ? GetProcAddress(localNtdll, "DbgUiRemoteBreakin") : nullptr;
        if(!localStart || !mMainProcess.dwProcessId)
            return 0;
        auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
                                                 mMainProcess.dwProcessId);
        if(snapshot == INVALID_HANDLE_VALUE)
            return 0;
        MODULEENTRY32W module = {};
        module.dwSize = sizeof(module);
        ULONG_PTR result = 0;
        if(Module32FirstW(snapshot, &module))
        {
            do
            {
                if(!_wcsicmp(module.szModule, L"ntdll.dll"))
                {
                    result = (ULONG_PTR)module.modBaseAddr +
                             (ULONG_PTR)localStart - (ULONG_PTR)localNtdll;
                    break;
                }
            }
            while(Module32NextW(snapshot, &module));
        }
        CloseHandle(snapshot);
        return result;
    }

    bool requestPauseBreakIn()
    {
        auto startAddress = pauseBreakInStartAddress();
        if(!startAddress)
        {
            SetLastError(ERROR_PROC_NOT_FOUND);
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mPauseMutex);
            mPauseBreakInExpected = true;
            mPauseBreakInStart = startAddress;
            mPauseBreakInThreadId = 0;
        }
        if(DebugBreakProcess(mMainProcess.hProcess))
            return true;
        {
            std::lock_guard<std::mutex> lock(mPauseMutex);
            mPauseBreakInExpected = false;
            mPauseBreakInStart = 0;
            mPauseBreakInThreadId = 0;
        }
        return false;
    }

    void recordPauseBreakpoint(ULONGLONG generation, ULONG_PTR address)
    {
        bool orphaned = false;
        {
            std::lock_guard<std::mutex> lock(mPauseMutex);
            if(mPauseCallback && mPauseGeneration == generation)
                mPauseBreakpointAddress = address;
            else
                orphaned = true;
        }
        if(orphaned && mProcess && address)
            mProcess->DeleteBreakpoint(address);
    }

    void clearPauseBreakpoint(ULONGLONG generation, ULONG_PTR address)
    {
        {
            std::lock_guard<std::mutex> lock(mPauseMutex);
            if(mPauseGeneration == generation && mPauseBreakpointAddress == address)
                mPauseBreakpointAddress = 0;
        }
        if(mProcess && address)
            mProcess->DeleteBreakpoint(address);
    }

    void completePause(ULONG_PTR hitBreakpointAddress = 0)
    {
        TITANCBPAUSE callback = nullptr;
        ULONG_PTR bpAddress = 0;
        {
            std::lock_guard<std::mutex> lock(mPauseMutex);
            callback = mPauseCallback;
            bpAddress = mPauseBreakpointAddress;
            mPauseCallback = nullptr;
            mPauseRequestTime = 0;
            mPauseBreakpointAddress = 0;
            mPauseGeneration++;
            mPauseBreakInExpected = false;
            mPauseBreakInStart = 0;
            mPauseBreakInThreadId = 0;
        }
        if(bpAddress && bpAddress != hitBreakpointAddress && mProcess)
            mProcess->DeleteBreakpoint(bpAddress);
        if(callback)
            callback();
    }

    void cancelPause(bool deleteBreakpoint = false, bool resetBreakIn = true)
    {
        ULONG_PTR bpAddress = 0;
        {
            std::lock_guard<std::mutex> lock(mPauseMutex);
            bpAddress = mPauseBreakpointAddress;
            mPauseCallback = nullptr;
            mPauseRequestTime = 0;
            mPauseBreakpointAddress = 0;
            mPauseGeneration++;
            if(resetBreakIn)
            {
                mPauseBreakInExpected = false;
                mPauseBreakInStart = 0;
                mPauseBreakInThreadId = 0;
            }
        }
        if(deleteBreakpoint && bpAddress && mProcess)
            mProcess->DeleteBreakpoint(bpAddress);
    }

    inline Registers::R registerFromDword(DWORD IndexOfRegister)
    {
        switch(IndexOfRegister)
        {
        case UE_EAX:
            return Registers::R::EAX;
        case UE_EBX:
            return Registers::R::EBX;
        case UE_ECX:
            return Registers::R::ECX;
        case UE_EDX:
            return Registers::R::EDX;
        case UE_EDI:
            return Registers::R::EDI;
        case UE_ESI:
            return Registers::R::ESI;
        case UE_EBP:
            return Registers::R::EBP;
        case UE_ESP:
            return Registers::R::ESP;
        case UE_EIP:
            return Registers::R::EIP;
        case UE_EFLAGS:
            return Registers::R::EFlags;
        case UE_DR0:
            return Registers::R::DR0;
        case UE_DR1:
            return Registers::R::DR1;
        case UE_DR2:
            return Registers::R::DR2;
        case UE_DR3:
            return Registers::R::DR3;
        case UE_DR6:
            return Registers::R::DR6;
        case UE_DR7:
            return Registers::R::DR7;
#ifdef _WIN64
        case UE_RAX:
            return Registers::R::RAX;
        case UE_RBX:
            return Registers::R::RBX;
        case UE_RCX:
            return Registers::R::RCX;
        case UE_RDX:
            return Registers::R::RDX;
        case UE_RDI:
            return Registers::R::RDI;
        case UE_RSI:
            return Registers::R::RSI;
        case UE_RBP:
            return Registers::R::RBP;
        case UE_RSP:
            return Registers::R::RSP;
        case UE_RIP:
            return Registers::R::RIP;
        case UE_RFLAGS:
            return Registers::R::EFlags;
        case UE_R8:
            return Registers::R::R8;
        case UE_R9:
            return Registers::R::R9;
        case UE_R10:
            return Registers::R::R10;
        case UE_R11:
            return Registers::R::R11;
        case UE_R12:
            return Registers::R::R12;
        case UE_R13:
            return Registers::R::R13;
        case UE_R14:
            return Registers::R::R14;
        case UE_R15:
            return Registers::R::R15;
#endif //_WIN64
        case UE_CIP:
            return Registers::R::GIP;
        case UE_CSP:
            return Registers::R::GSP;
        case UE_SEG_GS:
            return Registers::R::GS;
        case UE_SEG_FS:
            return Registers::R::FS;
        case UE_SEG_ES:
            return Registers::R::ES;
        case UE_SEG_DS:
            return Registers::R::DS;
        case UE_SEG_CS:
            return Registers::R::CS;
        case UE_SEG_SS:
            return Registers::R::SS;
        default:
            return Registers::R::Invalid;
        }
    }

    std::unordered_map<HANDLE, Thread*> threadFromHandleCache;

    // Disable warnings about pointer truncation for the THREAD_BASIC_INFORMATION
#pragma warning(push)
#pragma warning(disable: 4311 4302)
    Thread* threadFromHandle(HANDLE hThread)
    {
        auto found = threadFromHandleCache.find(hThread);
        if(found != threadFromHandleCache.end())
            return found->second;
        auto result = [this, hThread]() -> Thread*
        {
            THREAD_BASIC_INFORMATION tbi;
            if(!getThreadInfo(hThread, tbi))
                return nullptr;
            auto foundP = mProcesses.find(uint32(uintptr_t(tbi.ClientId.UniqueProcess)));
            if(foundP == mProcesses.end())
                return nullptr;
            auto foundT = foundP->second->threads.find(uint32(uintptr_t(tbi.ClientId.UniqueThread)));
            if(foundT == foundP->second->threads.end())
                return nullptr;
            return foundT->second.get();
        }();
        if(result)
            threadFromHandleCache[hThread] = result;
        return result;
    }
#pragma warning(pop)

    std::unordered_map<HANDLE, Process*> processFromHandleCache;

    Process* processFromHandle(HANDLE hProcess)
    {
        auto found = processFromHandleCache.find(hProcess);
        if(found != processFromHandleCache.end())
            return found->second;
        auto result = [this, hProcess]() -> Process*
        {
            auto foundP = mProcesses.find(GetProcessId(hProcess));
            if(foundP == mProcesses.end())
                return nullptr;
            return foundP->second.get();
        }();
        if(result)
            processFromHandleCache[hProcess] = result;
        return result;
    }

    static HardwareType hwtypeFromTitan(DWORD type)
    {
        switch(type)
        {
        case UE_HARDWARE_EXECUTE:
            return HardwareType::Execute;
        case UE_HARDWARE_WRITE:
            return HardwareType::Write;
        case UE_HARDWARE_READWRITE:
            return HardwareType::Access;
        default:
            return HardwareType::Access;
        }
    }

    static HardwareSize hwsizeFromTitan(DWORD size)
    {
        switch(size)
        {
        case UE_HARDWARE_SIZE_1:
            return HardwareSize::SizeByte;
        case UE_HARDWARE_SIZE_2:
            return HardwareSize::SizeWord;
        case UE_HARDWARE_SIZE_4:
            return HardwareSize::SizeDword;
#ifdef _WIN64
        case UE_HARDWARE_SIZE_8:
            return HardwareSize::SizeQword;
#endif //_WIN64
        default:
            return HardwareSize::SizeByte;
        }
    }

    static MemoryType memtypeFromTitan(DWORD type)
    {
        switch(type)
        {
        case UE_MEMORY:
            return MemoryType::Access;
        case UE_MEMORY_READ:
            return MemoryType::Read;
        case UE_MEMORY_WRITE:
            return MemoryType::Write;
        case UE_MEMORY_EXECUTE:
            return MemoryType::Execute;
        default:
            return MemoryType::Access;
        }
    }

    static DWORD setDebugPrivilege(HANDLE hProcess, bool bEnablePrivilege)
    {
        DWORD dwLastError;
        HANDLE hToken = 0;
        if(!OpenProcessToken(hProcess, TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken))
        {
            dwLastError = GetLastError();
            if(hToken)
                CloseHandle(hToken);
            return dwLastError;
        }
        TOKEN_PRIVILEGES tokenPrivileges;
        memset(&tokenPrivileges, 0, sizeof(TOKEN_PRIVILEGES));
        LUID luid;
        if(!LookupPrivilegeValue(NULL, SE_DEBUG_NAME, &luid))
        {
            dwLastError = GetLastError();
            CloseHandle(hToken);
            return dwLastError;
        }
        tokenPrivileges.PrivilegeCount = 1;
        tokenPrivileges.Privileges[0].Luid = luid;
        if(bEnablePrivilege)
            tokenPrivileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        else
            tokenPrivileges.Privileges[0].Attributes = 0;
        AdjustTokenPrivileges(hToken, FALSE, &tokenPrivileges, sizeof(TOKEN_PRIVILEGES), NULL, NULL);
        dwLastError = GetLastError();
        CloseHandle(hToken);
        return dwLastError;
    }

    static DWORD GetNtBuildNumberWindows7()
    {
        auto p_RtlGetVersion = (NTSTATUS(WINAPI*)(PRTL_OSVERSIONINFOW))GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
        RTL_OSVERSIONINFOW info = { sizeof(info) };
        if(p_RtlGetVersion && p_RtlGetVersion(&info) == 0)
            return info.dwBuildNumber;
        else
            return 0;
    }

    static DWORD GetNtBuildNumber()
    {
        // https://www.vergiliusproject.com/kernels/x64/Windows%2010%20%7C%202016/1507%20Threshold%201/_KUSER_SHARED_DATA
        auto NtBuildNumber = *(DWORD*)(0x7FFE0000 + 0x260);
        if(NtBuildNumber == 0)
        {
            // Older versions of Windows
            static DWORD NtBuildNumber7 = GetNtBuildNumberWindows7();
            NtBuildNumber = NtBuildNumber7;
        }
        return NtBuildNumber;
    }

    static bool isAtleastVista()
    {
        return GetNtBuildNumber() >= 6000;
    }

    //Quote from The Ultimate Anti-Debugging Reference by Peter Ferrie
    //Flags field exists at offset 0x0C in the heap on the 32-bit versions of Windows NT, Windows 2000, and Windows XP; and at offset 0x40 on the 32-bit versions of Windows Vista and later.
    //Flags field exists at offset 0x14 in the heap on the 64-bit versions of Windows XP, and at offset 0x70 in the heap on the 64-bit versions of Windows Vista and later.
    //ForceFlags field exists at offset 0x10 in the heap on the 32-bit versions of Windows NT, Windows 2000, and Windows XP; and at offset 0x44 on the 32-bit versions of Windows Vista and later.
    //ForceFlags field exists at offset 0x18 in the heap on the 64-bit versions of Windows XP, and at offset 0x74 in the heap on the 64-bit versions of Windows Vista and later.
    static int getHeapFlagsOffset(bool x64)
    {
        if(x64)  //x64 offsets
        {
            if(isAtleastVista())
            {
                return 0x70;
            }
            else
            {
                return 0x14;
            }
        }
        else //x86 offsets
        {
            if(isAtleastVista())
            {
                return 0x40;
            }
            else
            {
                return 0x0C;
            }
        }
    }

    static int getHeapForceFlagsOffset(bool x64)
    {
        if(x64)  //x64 offsets
        {
            if(isAtleastVista())
            {
                return 0x74;
            }
            else
            {
                return 0x18;
            }
        }
        else //x86 offsets
        {
            if(isAtleastVista())
            {
                return 0x44;
            }
            else
            {
                return 0x10;
            }
        }
    }

#ifndef _WIN64
    static bool isThisProcessWow64()
    {
        typedef BOOL(WINAPI * tIsWow64Process)(HANDLE hProcess, PBOOL Wow64Process);
        BOOL bIsWow64 = FALSE;
        static auto fnIsWow64Process = (tIsWow64Process)GetProcAddress(GetModuleHandleA("kernel32.dll"), "IsWow64Process");

        if(fnIsWow64Process)
        {
            fnIsWow64Process(GetCurrentProcess(), &bIsWow64);
        }

        return (bIsWow64 != FALSE);
    }
#endif

    bool EngineExtractResource(const char* szResourceName, const wchar_t* szExtractedFileName)
    {
        bool result = false;
        HRSRC hResource = FindResourceA(engineHandle, (LPCSTR)szResourceName, "BINARY");
        if(hResource != NULL)
        {
            HGLOBAL hResourceGlobal = LoadResource(engineHandle, hResource);
            if(hResourceGlobal != NULL)
            {
                DWORD ResourceSize = SizeofResource(engineHandle, hResource);
                LPVOID ResourceData = LockResource(hResourceGlobal);
                HANDLE hFile = CreateFileW(szExtractedFileName, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
                if(hFile != INVALID_HANDLE_VALUE)
                {
                    DWORD NumberOfBytesWritten;
                    if(WriteFile(hFile, ResourceData, ResourceSize, &NumberOfBytesWritten, NULL))
                        result = true;
                    CloseHandle(hFile);
                }
            }
        }
        return result;
    }

    bool TryExtractDllLoader(bool failedBefore = false)
    {
        wchar_t* szPath = wcsrchr(szDebuggeeName, L'\\');
        if(szPath)
            szPath[1] = '\0';
        wchar_t DLLLoaderName[64] = L"";
#ifdef _WIN64
        swprintf_s(DLLLoaderName, L"DLLLoader64_%.4X.exe", GetTickCount() & 0xFFFF);
#else
        swprintf_s(DLLLoaderName, L"DLLLoader32_%.4X.exe", GetTickCount() & 0xFFFF);
#endif //_WIN64
        wcscat_s(szDebuggeeName, DLLLoaderName);
#ifdef _WIN64
        if(EngineExtractResource("LOADERX64", szDebuggeeName))
#else
        if(EngineExtractResource("LOADERX86", szDebuggeeName))
#endif //_WIN64
            return true;
        return !failedBefore &&
               GetModuleFileNameW(engineHandle, szDebuggeeName, _countof(szDebuggeeName)) &&
               TryExtractDllLoader(true);
    }

private: //variables
    bool mSetDebugPrivilege = false;
    bool mWow64SingleStepWorkaround = true;
    std::mutex mPauseMutex;
    TITANCBPAUSE mPauseCallback = nullptr;
    ULONGLONG mPauseRequestTime = 0;
    ULONG_PTR mPauseBreakpointAddress = 0;
    ULONGLONG mPauseGeneration = 0;
    bool mPauseBreakInExpected = false;
    ULONG_PTR mPauseBreakInStart = 0;
    DWORD mPauseBreakInThreadId = 0;
    typedef void(*CUSTOMHANDLER)(const void*);
    typedef void(*STEPCALLBACK)();
    typedef STEPCALLBACK BPCALLBACK;
    typedef CUSTOMHANDLER HWBPCALLBACK;
    typedef CUSTOMHANDLER MEMBPCALLBACK;
    CUSTOMHANDLER mCbCREATEPROCESS = nullptr;
    CUSTOMHANDLER mCbEXITPROCESS = nullptr;
    CUSTOMHANDLER mCbCREATETHREAD = nullptr;
    CUSTOMHANDLER mCbEXITTHREAD = nullptr;
    CUSTOMHANDLER mCbSYSTEMBREAKPOINT = nullptr;
    CUSTOMHANDLER mCbLOADDLL = nullptr;
    CUSTOMHANDLER mCbUNLOADDLL = nullptr;
    CUSTOMHANDLER mCbOUTPUTDEBUGSTRING = nullptr;
    CUSTOMHANDLER mCbUNHANDLEDEXCEPTION = nullptr;
    CUSTOMHANDLER mCbDEBUGEVENT = nullptr;
    STEPCALLBACK mCbATTACHBREAKPOINT = nullptr;
    PROCESS_INFORMATION* mAttachProcessInfo = nullptr;
    wchar_t szDebuggeeName[MAX_PATH] = L"";
};
