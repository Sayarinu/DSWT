#ifndef WT_TEST_NNS_FND_H
#define WT_TEST_NNS_FND_H

#include <nitro.h>

typedef void *NNSFndHeapHandle;

NNSFndHeapHandle NNS_FndCreateExpHeap(void *, u32);
void NNS_FndDestroyExpHeap(NNSFndHeapHandle);
void *NNS_FndAllocFromExpHeapEx(NNSFndHeapHandle, u32, int);
void NNS_FndFreeToExpHeap(NNSFndHeapHandle, void *);

#endif
