#ifndef CP_SAVE_GTS_H
#define CP_SAVE_GTS_H

#include <stdint.h>

typedef enum {
    CP_GTS_UNKNOWN, CP_GTS_NO_PROFILE, CP_GTS_NO_DEPOSIT, CP_GTS_DEPOSIT
} CpGtsStatus;

typedef struct {
    uint32_t profileId; /* Zero when the save has no GTS identity. */
    CpGtsStatus status;
} CpGtsSaveState;

/* The retail GTS slot and its u16 listing flag. Generation IV uses offsets
 * in the general block. Generation V has a separate block. */
enum {
    CP_GTS_DP_SLOT = 0x73E8, CP_GTS_PT_SLOT = 0x8080, CP_GTS_HGSS_SLOT = 0x6910,
    CP_GTS_GEN5_BLOCK = 0x2E, CP_GTS_LISTED = 0xEC
};

#endif
