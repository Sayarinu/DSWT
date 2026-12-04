#ifndef WT_TEST_WCM_H
#define WT_TEST_WCM_H

enum { WCM_PHASE_DCF = 9 };
enum { WCM_RESULT_SUCCESS, WCM_RESULT_FAILURE, WCM_RESULT_FATAL_ERROR };

int WCM_GetPhase(void);
int WCM_DisconnectAsync(void);

#endif
