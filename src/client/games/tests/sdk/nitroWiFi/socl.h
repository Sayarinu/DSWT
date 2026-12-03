#ifndef WT_TEST_SOCL_H
#define WT_TEST_SOCL_H

#include <nitro.h>

enum { SOCL_EWOULDBLOCK = -6, SOCL_EINPROGRESS = -26, SOCL_EALREADY = -7 };

int SOCL_TcpSocket(void);
void SOCL_SetNoBlock(int);
int SOCL_Connect(int, u16 port, u32 address);
int SOCL_WriteNoBlock(int, const void *, int, u16, u32);
int SOCL_ReadNoBlock(int, void *, int, u16 *, u32 *);
int SOCL_Close(int);
BOOL SOCL_IsClosed(int);
void SOCLi_TrashSocket(void);

#endif
