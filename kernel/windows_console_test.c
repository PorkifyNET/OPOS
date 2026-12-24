/*
 * Windows console test for Wine on OPOS (docs/windows-programs.md, step 1):
 * console output, a file, two threads with their own TEB (FS in 32-bit
 * code, GS in 64-bit) and a caught access violation.
 * "make windows-tests" builds it for 32-bit and 64-bit with MinGW.
 */
#include <windows.h>
#include <stdio.h>

static int failures;
#define CHECK(c) do { if (!(c)) { \
    printf("FAIL %d %s\n", __LINE__, #c); failures++; } } while (0)

static volatile ULONG_PTR fault_address;

static LONG CALLBACK on_fault(EXCEPTION_POINTERS *e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    fault_address = e->ExceptionRecord->ExceptionInformation[1];
/* The faulting store, "movl %edx, (%eax)" or "(%rax)", is 2 bytes. */
#ifdef _WIN64
    e->ContextRecord->Rip += 2;
#else
    e->ContextRecord->Eip += 2;
#endif
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* The last error lives in the TEB: another thread's shows a mixed-up one. */
static DWORD WINAPI teb_loop(void *argument) {
    DWORD mine = (DWORD)(ULONG_PTR)argument;
    DWORD id = GetCurrentThreadId();
    DWORD end = GetTickCount() + 1000;
    SetLastError(mine);
    while ((LONG)(end - GetTickCount()) > 0) {
        for (int i = 0; i < 100000; i++) {
            if (GetLastError() != mine || GetCurrentThreadId() != id) {
                return 1;
            }
        }
        Sleep(0);
        SetLastError(mine);
    }
    return 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("hello from a %d-bit Windows program\n", (int)sizeof(void *) * 8);

    char path[MAX_PATH + 16] = "";
    CHECK(GetTempPathA(MAX_PATH, path) != 0);
    strcat(path, "wintest.txt");
    HANDLE file = CreateFileA(path, GENERIC_WRITE | GENERIC_READ, 0,
                              NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD count = 0;
        char text[8] = {0};
        CHECK(WriteFile(file, "file ok", 7, &count, NULL) && count == 7);
        SetFilePointer(file, 0, NULL, FILE_BEGIN);
        CHECK(ReadFile(file, text, 7, &count, NULL) && count == 7);
        CHECK(strcmp(text, "file ok") == 0);
        CloseHandle(file);
        CHECK(DeleteFileA(path));
    }

    HANDLE thread = CreateThread(NULL, 0, teb_loop, (void *)2, 0, NULL);
    CHECK(thread != NULL);
    CHECK(teb_loop((void *)1) == 0);
    if (thread != NULL) {
        DWORD result = 1;
        CHECK(WaitForSingleObject(thread, 30000) == WAIT_OBJECT_0);
        CHECK(GetExitCodeThread(thread, &result) && result == 0);
        CloseHandle(thread);
    }

    AddVectoredExceptionHandler(1, on_fault);
    __asm__ volatile("movl %1, (%0)" : : "a"((void *)0x10), "d"(1) : "memory");
    CHECK(fault_address == 0x10);

    printf(failures ? "FAILED %d\n" : "ALL OK\n", failures);
    return failures != 0;
}
