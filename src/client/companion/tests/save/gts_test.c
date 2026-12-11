#include <stdio.h>

#if defined(FX5_GAME)
#include "../adapter/gen5_fixture.h"
static Fx5File file;
static CpFile io = { &file, Fx5Read, Fx5Write, Fx5Sync, Fx5Size };
#else
#include "../adapter/save_fixture.h"
static FxFile file;
static CpFile io = { &file, FxRead, FxWrite, FxSync, FxSize };
#endif

static CpSaveImage image;
static unsigned char before[CP_SAVE_FILE_SIZE];

static void Load(uint32_t profile, unsigned listed)
{
#if defined(FX5_GAME)
    Fx5Build(&file, NULL, 0, 40);
    Fx5W32(Fx5Block(&file, 0, FX5_TRAINER) + 0x18, profile);
    unsigned char *slot = Fx5Block(&file, 0, FX5_GTS);
    memset(slot, 0x55, 220);
    Fx5W16(slot + 0xEC, listed);
    Fx5SealBoth(&file, 40);
    assert(Fx5Load(&image, &io) == CP_SAVE_OK);
#else
    FxBuild(&file, NULL, 0);
    for (unsigned half = 0; half < 2; ++half) {
        unsigned char *general = FxGeneral(&file, half);
        FxPut32(general + 0x4C, half ? profile : 77);
        memset(general + FX_GTS, 0x55, FX_MON);
        FxPut16(general + FX_GTS_FLAG, half ? listed : !listed);
        FxSeal(&file, half, 0, 10 + half, 20 + half);
    }
    assert(FxLoad(&image, &io) == CP_SAVE_OK && image.currentHalf[0] == 1);
#endif
    memcpy(before, image.bytes, sizeof(before));
}

int main(void)
{
    assert(CpSaveImage_GtsStatus(&image) == CP_GTS_UNKNOWN);
    Load(0, 0);
    assert(CpSaveImage_GtsStatus(&image) == CP_GTS_NO_PROFILE);
    Load(0x10000, 0);
    assert(CpSaveImage_GtsStatus(&image) == CP_GTS_NO_DEPOSIT);
    Load(0x10000, 1);
    assert(CpSaveImage_GtsStatus(&image) == CP_GTS_DEPOSIT);
    assert(memcmp(before, image.bytes, sizeof(before)) == 0);
    puts("PASS loaded retail copy: missing owner, retired slot, and active GTS deposit");
    return 0;
}
