// Ghostbusters Arcade: enable its IR backend and handle an absent shader
// backup listed in the shipping integrity manifest.

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "rawthrills.h"
#include "../log/log.h"
#include "../config/config.h"

static int (*inputInitOrig)(int flags);
static int (*checkFileOrig)(const char *path, void *buffer, int length);
static int (*aimWindowOrig)(int slot, float low, float high);
static int aimWindowSwap;

// Ghostbusters' own aim space runs the other way round from the picture: the
// calibration hands the axis window (slot +0x24/+0x28/+0x2c) either as
// 0.1,0.9 or as 0.9,0.1 depending only on which corner was asked for first,
// and only the 0.9,0.1 one leaves the sighting on the corner being aimed at.
// A desktop pointer shooting the corners in the order the game asks for lands
// on 0.1,0.9, so the pointer is drawn mirrored. The raw range (slot
// +0x14/+0x18) is untouched here: it is what the aim is computed from, and
// rtIo already sorts it.
static int aimWindow(int slot, float low, float high)
{
    switch (slot)
    {
    case 0x14b: // player 1 Y
    case 0x14c: // player 1 X
    case 0x156: // player 2 Y
    case 0x157: // player 2 X
        if (aimWindowSwap)
            return aimWindowOrig(slot, low > high ? low : high, low > high ? high : low);
        break;
    default:
        break;
    }
    return aimWindowOrig(slot, low, high);
}

static int inputInit(int flags)
{
    // This build requests 0x482 even though its default gun map needs IR.
    return inputInitOrig(flags | 4);
}

static int checkFile(const char *path, void *buffer, int length)
{
    static const char backup[] = "/pm/g6/ghostb/data/prod/shaders/shader7_sk/vert.gls.bak";
    char local[PATH_MAX];

    // Only the checksum-only request for this unused, missing backup is
    // exempt. A present backup and every runtime asset are still checked.
    if (path && !buffer && !strcmp(path, backup))
    {
        int n = snprintf(local, sizeof(local), "%s/%s", rtGameDir(), backup + 4);
        if (n > 0 && n < (int)sizeof(local) && access(local, F_OK) != 0 && errno == ENOENT)
            return 0;
    }
    return checkFileOrig(path, buffer, length);
}

void rtGbInstall(const RtGame *game)
{
    (void)game;
    // Its gun axes run opposite to the desktop pointer's: the calibration
    // asks for the corners in the picture's order, so the pointer must be
    // reported the same way. Both are switchable from the ini.
    // The section as the operator writes it (a capital or a space should not
    // lose the switch), and the resolved values on the console: the loader's
    // logger does not reach it.
    static const char *const sections[] = {"Ghostbusters", "ghostbusters", "GHOSTBUSTERS", "GB", "gb",
                                           "Ghostbusters Arcade", "GhostbustersArcade", NULL};
    int flipX = -1, flipY = -1;
    const char *used = NULL;

    for (const char *const *section = sections; *section && flipX < 0 && flipY < 0; section++)
    {
        flipX = configIniFlag(*section, "GUN_FLIP_X", -1);
        flipY = configIniFlag(*section, "GUN_FLIP_Y", -1);
        if (flipX >= 0 || flipY >= 0)
            used = *section;
    }
    rtGunInvertXAim = flipX >= 0 ? flipX : 0;
    rtGunInvertYAim = flipY >= 0 ? flipY : 0;
    printf("[GB] ini [%s] GUN_FLIP_X=%d GUN_FLIP_Y=%d\n", used ? used : "none", rtGunInvertXAim, rtGunInvertYAim);
    fflush(stdout);
    // On by default: it is the fix for the mirrored calibration. 0 lets the
    // game keep the window it derives (a cabinet gun's behaviour).
    {
        int swap = -1;
        for (const char *const *section = sections; *section && swap < 0; section++)
            swap = configIniFlag(*section, "GUN_WINDOW_SWAP", -1);
        aimWindowSwap = swap >= 0 ? (swap != 0) : 1;
        printf("[GB] GUN_WINDOW_SWAP=%d\n", aimWindowSwap);
        fflush(stdout);
    }
    inputInitOrig = rtTrampoline("InputInit", 6);
    if (!inputInitOrig || rtDetour("InputInit", inputInit) != 0)
        log_error("Ghostbusters: IR input backend could not be enabled");
    // push ebp; mov esp,ebp; sub $0x1d8,esp (9 whole bytes).
    checkFileOrig = rtTrampoline("CheckFileIntegrity", 9);
    if (!checkFileOrig || rtDetour("CheckFileIntegrity", checkFile) != 0)
        log_error("Ghostbusters: missing shader backup exception could not be installed");
    // push ebp; mov ebp,esp; sub $0x28,esp (6 whole bytes).
    aimWindowOrig = rtTrampoline("AimWindowSet", 6);
    if (!aimWindowOrig || rtDetour("AimWindowSet", aimWindow) != 0)
        log_error("Ghostbusters: gun aim window could not be corrected");
}
