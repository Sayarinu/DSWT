#ifndef WT_TEST_DWC_H
#define WT_TEST_DWC_H

#include <nitro.h>

typedef int DWCAllocType;
typedef void *(*DWCAllocEx)(DWCAllocType, u32, int);
typedef void (*DWCFreeEx)(DWCAllocType, void *, u32);

typedef struct DWCACConfig {
    void *(*alloc)(u32, s32);
    void (*free)(u32, void *, s32);
    int dmaNo, powerMode;
    struct { BOOL skipNetCheck; } option;
} DWCACConfig;

enum { DWC_AC_STATE_COMPLETE = 1 };

void *DWC_Alloc(DWCAllocType, u32);
void DWC_Free(DWCAllocType, void *, u32);
void DWC_SetMemFunc(DWCAllocEx, DWCFreeEx);
void DWC_ClearError(void);
BOOL DWC_AC_Create(DWCACConfig *);
void DWC_AC_Process(void);
int DWC_AC_GetStatus(void);
BOOL DWC_AC_Destroy(void);

#endif
