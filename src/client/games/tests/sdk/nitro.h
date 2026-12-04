/* Host stand-ins for the NitroSDK types and calls network.c uses. u32 holds a
 * pointer here because the DS code stores stack addresses in it. */
#ifndef WT_TEST_NITRO_H
#define WT_TEST_NITRO_H

#include <stdint.h>

typedef uintptr_t u32;
typedef int32_t s32;
typedef uint16_t u16;
typedef uint8_t u8;
typedef uint64_t OSTick;
typedef int BOOL;
typedef int OSIntrMode;
#define TRUE 1
#define FALSE 0

typedef struct OSThread {
    u32 stackTop, stackBottom;
    void (*function)(void *);
    void *arg;
    BOOL terminated;
} OSThread;

enum { OS_STACK_NO_ERROR };

OSIntrMode OS_DisableInterrupts(void);
void OS_RestoreInterrupts(OSIntrMode);
OSTick OS_GetTick(void);
#define OS_SecondsToTicks(seconds) ((OSTick)(seconds) * 1000000u)
#define OS_TicksToMilliSeconds(ticks) ((ticks) / 1000u)
void OS_Sleep(u32);
void OS_CreateThread(OSThread *, void (*)(void *), void *, void *stack, u32 size, u32 priority);
void OS_WakeupThreadDirect(OSThread *);
BOOL OS_IsThreadTerminated(OSThread *);
void OS_JoinThread(OSThread *);
u32 OS_GetThreadPriority(OSThread *);
OSThread *OS_GetCurrentThread(void);
int OS_GetStackStatus(OSThread *);

#endif
