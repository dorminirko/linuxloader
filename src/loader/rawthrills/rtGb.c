// Ghostbusters Arcade: enable its IR backend, handle an absent shader backup
// listed in the shipping integrity manifest, and keep its settings save from
// dying on two separate faults (a starved pool and a divide by zero).

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "rawthrills.h"
#include "../log/log.h"
#include "../config/config.h"

static int (*inputInitOrig)(int flags);
static int (*checkFileOrig)(const char *path, void *buffer, int length);

static int (*boardOpenOrig)(void);
static int (*rioConnectOrig)(void);

// After a settings save the engine reopens its I/O board: on this dump the
// RIO library cannot reach a board and the engine keeps asking. Both calls
// are named, so the log says whether it is retrying or stuck after giving up.
static int boardOpenLog(void)
{
    int r = boardOpenOrig ? boardOpenOrig() : -1;

    printf("linuxloader: engine board open -> %d\n", r);
    fflush(stdout);
    return r;
}

static int rioConnectLog(void)
{
    int r = rioConnectOrig ? rioConnectOrig() : -1;

    printf("linuxloader: RIO_Connect -> %d\n", r);
    fflush(stdout);
    return r;
}

// ---------------------------------------------------------------------------
// Fault 1: the coin rescale divides by a unit that can be zero.
//
// The save path at 0x0816879C calls 0x080B3900 with (divisor, unit) where the
// divisor is the global at 0x08EFB4A0. Inside, after reading "coin0Value":
//
//   0x080B3944  mov  edx,ebx            ; ebx = divisor
//   0x080B3946  cmp  ebx,eax            ; ebx >= value -> keep the value
//   0x080B394A  jge  0x080B3957
//   0x080B3951  idiv ebx                ; #DE when ebx is 0 and value > 0
//
// and the function does not stop there: it rescales, then calls the settings
// writer 0x081669A0 for the coin keys. So a zero divisor kills the process in
// the middle of the save, which is why "change any adjustment, press save"
// takes the game down instantly.
//
// The call site is redirected here. A zero divisor is replaced by 1: the
// rescale becomes value - value % 1 == value, i.e. the stored credit is left
// exactly as the operator set it, and the rest of the function (including the
// write) still runs.
static int (*coinRoundOrig)(int divisor, int unit);

static int coinRound(int divisor, int unit)
{
    if (divisor <= 0)
    {
        printf("linuxloader: GB coin rescale divisor is %d, using 1 so the save completes\n", divisor);
        fflush(stdout);
        divisor = 1;
    }
    return coinRoundOrig ? coinRoundOrig(divisor, unit) : 0;
}

// Overwrite a 5 byte call (E8 rel32) so it reaches fn instead. Self contained:
// this file owns the page protection, nothing else in the tree is involved.
static int gbPatchCall(uintptr_t at, const void *fn)
{
    unsigned char *p = (unsigned char *)at;
    uint32_t rel = (uint32_t)((uintptr_t)fn - (at + 5u));

    if (p[0] != 0xE8)
    {
        printf("linuxloader: GB patch site %08X is %02X, not a call, skipped\n", (unsigned)at, p[0]);
        fflush(stdout);
        return -1;
    }
#ifdef _WIN32
    {
        DWORD old;

        if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old))
            return -1;
        p[0] = 0xE8;
        *(uint32_t *)(p + 1) = rel;
        FlushInstructionCache(GetCurrentProcess(), p, 5);
        VirtualProtect(p, 5, old, &old);
    }
#else
    if (mprotect((void *)(at & ~(uintptr_t)0xFFF), 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
        return -1;
    p[0] = 0xE8;
    *(uint32_t *)(p + 1) = rel;
    __builtin___clear_cache((char *)p, (char *)p + 5);
#endif
    return 0;
}

// ---------------------------------------------------------------------------
// Fault 2: the small memory pool classes run out during the same save.
//
// The engine builds its pools from two static tables: block sizes at
// 0x08A75020 (0x20 .. 0x80000) and how many blocks each pool holds at
// 0x08A75060. The 512 KB one (0x08A75084) is 1400 blocks, so MMS_Init() mallocs
// 700 MB for it.
//
// MMS_Init() creates ceil(count/8192) sub pools per class and never grows them
// again (its sub pool creator 0x080CFD20 has only two call sites, both inside
// 0x080D0420), so the table is the entire capacity of each class for the whole
// run. The load walks its object graph down to the last block of every small
// class; the save then wants a few hundred more 12..296 byte objects and gets
// NULL from every class. A failed MMS_Alloc walks up the class ladder and ends
// at the 512 KB pool, which is also empty, so the caller retries forever and
// the process sits there ("MMS_Alloc: could not find requested 1 blocks in
// pool 524288", "Parent free blocks: 0", 40 lines a second in gamelog.txt).
//
// So the pool tables are widened before the game reaches MMS_Init(): the
// allocator itself is left alone, every block the save gets is a real pool
// block and its free path stays consistent.
#define GB_POOL_512K_COUNT 0x08a75084u
#define GB_POOL_COUNT_TABLE 0x08a75060u
#define GB_POOL_512K_SIZE 0x08a75044u
#define GB_COIN_CALL_SITE 0x0816879cu
#define GB_COIN_RESCALE 0x080b3900u

// What is left of the probe points rtIo.c drives from its heartbeat. The
// tables are the fix now, so both are deliberately empty: nothing here touches
// the game's allocator any more.
void rtGbReserve(void)
{
}

void rtGbProbe(void)
{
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

// The section as the operator writes it (a capital or a space should not
// lose the switch), and the resolved values on the console: the loader's
// logger does not reach it.
static const char *gbIniSection(const char *const *sections, const char *key, int *value)
{
    for (const char *const *section = sections; *section; section++)
    {
        int v = configIniFlag(*section, key, -1);
        if (v >= 0)
        {
            *value = v;
            return *section;
        }
    }
    return NULL;
}

static void gbApplyPool(const RtGame *game)
{
    static const char *const sections[] = {"Ghostbusters", "ghostbusters", "GHOSTBUSTERS", "GB", "gb",
                                           "Ghostbusters Arcade", "GhostbustersArcade", NULL};
    volatile uint32_t *count = (volatile uint32_t *)(uintptr_t)GB_POOL_512K_COUNT;
    uint32_t blockSize = *(volatile uint32_t *)(uintptr_t)GB_POOL_512K_SIZE;
    uint32_t before = *count;
    int want = -1;

    (void)game;
    gbIniSection(sections, "POOL_512K_BLOCKS", &want);
    if (want <= 0)
        want = 1400;
    *count = (uint32_t)want;
    printf("[GB-early] table %08X: block size %u bytes, blocks %u -> %u\n", (unsigned)GB_POOL_512K_COUNT,
           (unsigned)blockSize, (unsigned)before, (unsigned)*count);

    // The block counts of the five small classes (32/64/128/256/512 bytes).
    {
        volatile uint32_t *tbl = (volatile uint32_t *)(uintptr_t)GB_POOL_COUNT_TABLE;
        // Fixed at 6. Measured on the dump: 3 is the least that still leaves
        // the save room to finish, and 7 pushes the 64 byte class to 70 sub
        // pools, past the 63-entry sub pool arrays inside the pool object,
        // which overflows them and the game never reaches its title screen.
        const int scale = 6;
        int i;

        for (i = 0; i < 5; i++)
        {
            uint32_t old = tbl[i];
            uint32_t grown = old * (uint32_t)scale;
            if (grown <= old)
                continue;
            tbl[i] = grown;
            printf("[GB-early] small class %u: blocks %u -> %u\n", (unsigned)(32u << i), (unsigned)old,
                   (unsigned)grown);
        }
    }
    fflush(stdout);
}

// Called from rtInit() next to the other install hooks, i.e. before the game's
// main runs MMS_Init(): the tables have to be in place by then, and the coin
// rescale has to be guarded before anything can press save. Kept apart from
// rtGbInstall so it applies even if the game callback is skipped.
void rtGbEarly(const RtGame *game)
{
    printf("[GB-early] Ghostbusters early install (crc32 %08X)\n", (unsigned)game->crc32);
    fflush(stdout);
    gbApplyPool(game);

    coinRoundOrig = (int (*)(int, int))(uintptr_t)GB_COIN_RESCALE;
    if (coinRoundOrig && gbPatchCall(GB_COIN_CALL_SITE, (const void *)coinRound) == 0)
        printf("[GB-early] coin rescale call at %08X now guarded\n", (unsigned)GB_COIN_CALL_SITE);
    else
        printf("[GB-early] coin rescale call at %08X NOT guarded\n", (unsigned)GB_COIN_CALL_SITE);
    fflush(stdout);
}

void rtGbInstall(const RtGame *game)
{
    static const char *const sections[] = {"Ghostbusters", "ghostbusters", "GHOSTBUSTERS", "GB", "gb",
                                           "Ghostbusters Arcade", "GhostbustersArcade", NULL};
    int flipX = -1, flipY = -1;
    const char *used;

    (void)game;
    // Its gun axes run opposite to the desktop pointer's: the calibration
    // asks for the corners in the picture's order, so the pointer must be
    // reported the same way. Both are switchable from the ini.
    used = gbIniSection(sections, "GUN_FLIP_X", &flipX);
    if (!used)
        used = gbIniSection(sections, "GUN_FLIP_Y", &flipY);
    rtGunInvertXAim = flipX >= 0 ? flipX : 0;
    rtGunInvertYAim = flipY >= 0 ? flipY : 0;
    printf("[GB] ini [%s] GUN_FLIP_X=%d GUN_FLIP_Y=%d\n", used ? used : "none", rtGunInvertXAim, rtGunInvertYAim);
    fflush(stdout);
    inputInitOrig = rtTrampoline("InputInit", 6);
    if (!inputInitOrig || rtDetour("InputInit", inputInit) != 0)
        log_error("Ghostbusters: IR input backend could not be enabled");
    // push ebp; mov esp,ebp; sub $0x1d8,esp (9 whole bytes).
    checkFileOrig = rtTrampoline("CheckFileIntegrity", 9);
    if (!checkFileOrig || rtDetour("CheckFileIntegrity", checkFile) != 0)
        log_error("Ghostbusters: missing shader backup exception could not be installed");

    boardOpenOrig = rtTrampoline("gb_board_open", 6);
    if (boardOpenOrig)
        rtDetour("gb_board_open", (void *)boardOpenLog);
    rioConnectOrig = rtTrampoline("gb_rio_connect", 6);
    if (rioConnectOrig)
        rtDetour("gb_rio_connect", (void *)rioConnectLog);
}
