// Ghostbusters Arcade: enable its IR backend, handle an absent shader backup
// listed in the shipping integrity manifest, and keep its memory pools from
// starving the operator-adjustment save.

#include <errno.h>
#include <limits.h>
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

// Operator adjustments are divided by the coin base increment unit when the
// currency type changes (ADJ "Current Type" -> Coins): the engine's rounding
// helper at 0x080b3900 reads the unit as its first argument and runs
// "idiv %ebx" at 0x080b3951 with nothing but "cmp %eax,%ebx; jge" in front of
// it, so a unit of 0 raises #DE and the kernel kills the process on the spot.
// Its only call site, 0x0816879c, becomes a call to this guard: with a zero
// unit the rounding is skipped, exactly the value the adjustment already had.
static int (*coinRoundOrig)(int unit, int value);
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

// The engine builds its memory pools from two static tables: block sizes at
// 0x08a75020 (0x20 .. 0x80000) and how many blocks each pool holds at
// 0x08a75060. The 512 KB one (0x08a75084) is 1400 blocks, so MMS_Init mallocs
// 700 MB for it. Saving an operator adjustment asks for one more 512 KB block;
// once the pool sits at its 1400-block ceiling the request fails and the caller
// retries forever ("MMS_Alloc: could not find requested 1 blocks in pool
// 524288" plus "total blocks, free blocks: 1400, 0" at 40 lines a second in
// /pmuser/gamelog.txt).
#define GB_POOL_512K_COUNT 0x08a75084u
#define GB_POOL_COUNT_TABLE 0x08a75060u
#define GB_POOL_512K_SIZE 0x08a75044u
#define GB_MMS_ALLOC_FAIL_LOG 0x080d3eecu
#define GB_POOL_TABLE 0x08e92ce0u
#define GB_WRITE_WSTRING_CALL 0x08302412u
#define GB_NODE_ALLOC_CALL 0x082E8F65u
#define GB_LOG_PRINTF 0x0813d4b0u

static int (*gbLogOrig)(const char *fmt, int a, int b);

// The wide-string write helper the save path uses right before it asks for the
// 512 KB block (0x082E9E63, called from 0x08302412). Printed once: what the
// tree is writing when the pool runs out.
static int (*gbWStringOrig)(void *src, void *dst);

static int gbWStringLog(void *src, void *dst)
{
    static int calls;
    const uint32_t *s = (const uint32_t *)src;
    int n = 0, i;

    if (src)
    {
        while (n < 1048576 && s[n])
            n++;
        if (n <= 32 || calls >= 64)
            return gbWStringOrig ? gbWStringOrig(src, dst) : -1;
        calls++;
        printf("linuxloader: GB node str #%d len=%d", calls, n);
        if (n > 2048)
        {
            printf(" head=\"");
            for (i = 0; i < 60 && i < n; i++)
            {
                int c = (int)s[i];
                printf("%c", (c >= 32 && c < 127) ? c : '.');
            }
            printf("\" tail=\"");
            for (i = (n > 60 ? n - 60 : 0); i < n; i++)
            {
                int c = (int)s[i];
                printf("%c", (c >= 32 && c < 127) ? c : '.');
            }
            printf("\"");
        }
        printf("\n");
        fflush(stdout);
    }
    return gbWStringOrig ? gbWStringOrig(src, dst) : -1;
}

// ---------------------------------------------------------------------------
// Hot patch on MMS_Alloc itself.
//
// The 512K pool is usable (two probe allocations of 524288 succeeded right
// after boot), but by the time the operator saves, the pool has no block left
// and the save path gets NULL. So: take a few 512K blocks out of circulation
// early, keep them here, and hand one back whenever a request that large fails.
// A handed-back block is a real pool block, so the game's own free path still
// accepts it.
//
// Entry prologue is push ebp / mov ebp,esp / push edi / push esi (5 whole
// bytes, no relative fixup), so the hook can copy it into a code cave and let
// the original run from 0x080D30B5.
#define GB_MMS_ALLOC_ENTRY 0x080d30b0u
#define GB_MMS_ALLOC_BODY 0x080d30b5u

static unsigned char *gbCave;
static void *(*gbAllocThunk)(unsigned size);

static void gbEmitJmp(unsigned char *at, const void *to)
{
    uintptr_t rel = (uintptr_t)to - ((uintptr_t)at + 5);
    at[0] = 0xE9;
    *(uint32_t *)(at + 1) = (uint32_t)rel;
}

static void gbEmitCall(unsigned char *at, const void *to)
{
    uintptr_t rel = (uintptr_t)to - ((uintptr_t)at + 5);
    at[0] = 0xE8;
    *(uint32_t *)(at + 1) = (uint32_t)rel;
}

static void *gbReserved[8];
static int gbReservedCount;
static unsigned char *gbBumpCur;
static unsigned gbBumpOff;
static unsigned gbBumpCount;
static int gbHandedOut;

static void *(*gbOrigAlloc)(unsigned size);

static int gbAllocSeen;

static void *mmAllocHook(unsigned size)
{
    void *p = gbOrigAlloc ? gbOrigAlloc(size) : 0;

    // Every call the game makes passes here; the failing save request has to
    // show up in this list or the call reaches the allocator by another entry.
    if (!p && gbAllocSeen < 20)
    {
        gbAllocSeen++;
        printf("linuxloader: GB alloc hook saw a failed request, size=%u\n", (unsigned)size);
        fflush(stdout);
    }

    // Small objects come in a constant stream (the settings tree is built node
    // by node): one whole 512K block per 20-byte request was burning the
    // reserve eight objects at a time. Carve the reserve up instead.
    if (!p && size > 0 && size <= 65536)
    {
        unsigned need = (size + 15u) & ~15u;

        if (!gbBumpCur || gbBumpOff + need > 524288u)
        {
            if (gbReservedCount > 0)
            {
                gbBumpCur = (unsigned char *)gbReserved[--gbReservedCount];
                gbBumpOff = 0x40;
            }
        }
        if (gbBumpCur && gbBumpOff + need <= 524288u)
        {
            p = gbBumpCur + gbBumpOff;
            gbBumpOff += need;
            gbBumpCount++;
            if (gbBumpCount <= 24 || (gbBumpCount % 500) == 0)
            {
                printf("linuxloader: GB bump serve #%u size=%u off=%u blocks left %d\n",
                       gbBumpCount, (unsigned)size, gbBumpOff, gbReservedCount);
                fflush(stdout);
            }
        }
    }

    if (!p && size > 65536 && size <= 524288 && gbReservedCount > 0)
    {
        p = gbReserved[--gbReservedCount];
        gbHandedOut++;
        printf("linuxloader: GB handing out reserved 512K block for size %u (left %d)\n", (unsigned)size, gbReservedCount);
        fflush(stdout);
    }
    return p;
}

static void gbInstallAllocHook(void)
{
    unsigned char *src = (unsigned char *)(uintptr_t)GB_MMS_ALLOC_ENTRY;
    unsigned char *cave;
    uintptr_t old;

    if (gbCave || src[0] != 0x55 || src[1] != 0x89 || src[2] != 0xE5 ||
        src[3] != 0x57 || src[4] != 0x56)
    {
        printf("linuxloader: GB alloc hook skipped (entry bytes %02X %02X %02X %02X %02X)\n",
               src[0], src[1], src[2], src[3], src[4]);
        fflush(stdout);
        return;
    }
#ifdef _WIN32
    cave = (unsigned char *)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
#else
    cave = (unsigned char *)mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    if (!cave)
        return;
    gbCave = cave;

    // [0..4] original prologue, [5] jump back into the function body
    memcpy(cave, src, 5);
    gbEmitJmp(cave + 5, (const void *)(uintptr_t)GB_MMS_ALLOC_BODY);

    // [32] cdecl thunk: mov 4(%esp),%eax ; push %eax ; call cave ; add $4,%esp ; ret
    {
        unsigned char *t = cave + 32;

        t[0] = 0x8B; t[1] = 0x44; t[2] = 0x24; t[3] = 0x04;   // mov 4(%esp),%eax
        t[4] = 0x50;                                          // push %eax
        gbEmitCall(t + 5, cave);                              // call trampoline
        t[10] = 0x83; t[11] = 0xC4; t[12] = 0x04;             // add $4,%esp
        t[13] = 0xC3;                                         // ret
        gbAllocThunk = (void *(*)(unsigned))t;
    }

    gbOrigAlloc = (void *(*)(unsigned))gbAllocThunk;

#ifdef _WIN32
    if (!VirtualProtect(src, 5, PAGE_EXECUTE_READWRITE, (DWORD *)&old))
    {
        printf("linuxloader: GB alloc hook VirtualProtect failed\n");
        fflush(stdout);
        return;
    }
#else
    if (mprotect((void *)((uintptr_t)src & ~0xFFFu), 4096, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
    {
        printf("linuxloader: GB alloc hook mprotect failed\n");
        fflush(stdout);
        return;
    }
#endif
    gbEmitJmp(src, (const void *)mmAllocHook);
#ifdef _WIN32
    VirtualProtect(src, 5, (DWORD)old, (DWORD *)&old);
    FlushInstructionCache(GetCurrentProcess(), src, 5);
#else
    __builtin___clear_cache((char *)src, (char *)src + 5);
#endif
    printf("linuxloader: GB MMS_Alloc entry hooked at %08X\n", (unsigned)GB_MMS_ALLOC_ENTRY);
    fflush(stdout);
}

// Take the blocks out of circulation long before the operator touches the
// test menu; the io hook runs when no allocator lock is held.
void rtGbReserve(void)
{
    int i;

    if (!gbAllocThunk || gbReservedCount)
        return;
    for (i = 0; i < 8; i++)
    {
        void *p = gbAllocThunk(524288);
        if (!p)
            break;
        gbReserved[gbReservedCount++] = p;
    }
    printf("linuxloader: GB reserved %d x 512K block(s)\n", gbReservedCount);
    fflush(stdout);
}

// Node data allocation inside 0x082E8EF2: (pool object, byte size) -> block.
static void *(*gbNodeAllocOrig)(void *pool, uint32_t size);

static void *gbNodeAllocLog(void *pool, uint32_t size)
{
    if (size >= 131072)
    {
        printf("linuxloader: GB node alloc size=%u\n", (unsigned)size);
        fflush(stdout);
    }
    return gbNodeAllocOrig ? gbNodeAllocOrig(pool, size) : 0;
}

// Direct probes against the game's own allocator, run once from the failure
// path: distinguishes "pool has no blocks" from "request exceeds pool ceiling".
static void *(*gbMmsAlloc)(unsigned size);
static void *(*gbMmsFree)(void *p);
static int gbProbing;

static void gbProbePool(void)
{
    void *a;

    if (gbProbing || !gbMmsAlloc)
        return;
    gbProbing = 1;
    a = gbMmsAlloc(524272);
    printf("linuxloader: GB probe MMS_Alloc(524272) -> %p\n", a);
    fflush(stdout);
    if (a && gbMmsFree)
    {
        gbMmsFree(a);
        printf("linuxloader: GB probe freed again\n");
        fflush(stdout);
    }
    a = gbMmsAlloc(524288);
    printf("linuxloader: GB probe MMS_Alloc(524288) -> %p\n", a);
    fflush(stdout);
    gbProbing = 0;
}

// Runs from the io hook (a point where the game's allocator lock is free):
// 524272 is exactly the pool ceiling, 524288 is what the save asks for.
void rtGbProbe(void)
{
    gbProbePool();
}

// Pool struct the dump describes: 0x14 total blocks, 0x04 free blocks,
// 0x1c subpools, 0x08/0x220 block ranges.
static void gbDumpPool(void)
{
    uint32_t *table = (uint32_t *)GB_POOL_TABLE;
    uint32_t *pool = (uint32_t *)(uintptr_t)table[9];
    int i;

    printf("linuxloader: GB pool9=%08X:", (unsigned)(uintptr_t)pool);
    if ((uintptr_t)pool > 0x1000 && (uintptr_t)pool < 0x80000000u)
    {
        for (i = 0; i < 12; i++)
            printf(" [%02X]=%08X", i * 4, pool[i]);
        printf(" [20]=%08X [218]=%08X [21C]=%08X [220]=%08X [2C0]=%08X",
               pool[0x20 / 4], pool[0x218 / 4], pool[0x21c / 4],
               pool[0x220 / 4], pool[0x2c0 / 4]);
    }
    printf("\n");
    fflush(stdout);
}

// Replaces the call that prints the pool dump: says once who asked for the
// block (the return addresses on the stack), then keeps the game's own dump
// for the first few failures and stays quiet afterwards so gamelog.txt does
// not grow by 400 KB every second.
static int gbAllocFailLog(const char *fmt, int blocks, int pool)
{
    static unsigned failures;

    failures++;
    if (failures == 1)
    {
        uint32_t *frame = (uint32_t *)__builtin_frame_address(0);
        int depth;

        printf("linuxloader: GB MMS_Alloc failed for %d block(s) in pool %d, caller stack:\n", blocks, pool);
        for (depth = 1; depth <= 8; depth++)
        {
            frame = (uint32_t *)(uintptr_t)frame[0];
            if (!frame)
                break;
            printf("linuxloader:   [%d] %08X\n", depth, frame[1]);
        }
        gbDumpPool();
        {
            uint32_t *table = (uint32_t *)GB_POOL_TABLE;
            int i;
            for (i = 0; i < 10; i++)
            {
                uint32_t *p2 = (uint32_t *)(uintptr_t)table[i];
                if ((uintptr_t)p2 > 0x1000 && (uintptr_t)p2 < 0x80000000u)
                    printf("linuxloader: GB pool[%d]=%08X block=%u max=%u total=%u free=%u subs=%u\n",
                           i, (unsigned)(uintptr_t)p2, p2[1], p2[2], p2[4], p2[5], p2[7]);
            }
        }
        fflush(stdout);
    }
    if (failures <= 3)
        return gbLogOrig ? gbLogOrig(fmt, blocks, pool) : 0;
    if (failures % 1000 == 0)
    {
        printf("linuxloader: GB MMS_Alloc still failing (%u failures)\n", failures);
        fflush(stdout);
    }
    return 0;
}

static int coinRound(int unit, int value)
{
    if (unit <= 0)
    {
        log_error("Ghostbusters: coin base increment unit is %d, skipping the coin value rounding "
                  "(the engine would divide by zero here)", unit);
        return 0;
    }
    return coinRoundOrig(unit, value);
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
    // MMS_Init() builds ceil(count/8192) sub pools per class and never grows
    // them again, so this table is the whole capacity of those classes. The
    // load walks its object graph to the last block of every class, which
    // leaves nothing for the settings write; widen them so it does not matter.
    {
        volatile uint32_t *tbl = (volatile uint32_t *)(uintptr_t)GB_POOL_COUNT_TABLE;
        // Fixed at 6: the load walks every small class down to its last block,
        // 3 is the least that still leaves room for the settings write and 7
        // pushes pool[1] to 70 sub pools, past the 63-entry sub pool arrays
        // inside the pool object, which crashes the game at start-up.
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
// main runs MMS_Init(): the pool ceiling has to be in place by then. Kept apart
// from rtGbInstall so it applies even if the game callback is skipped.
void rtGbEarly(const RtGame *game)
{
    printf("[GB-early] Ghostbusters early install (crc32 %08X)\n", (unsigned)game->crc32);
    fflush(stdout);
    gbApplyPool(game);

    // See coinRound: the currency recalculation after an operator adjustment.
    coinRoundOrig = (int (*)(int, int))(uintptr_t)0x080b3900;
    rtPatchCall(0x0816879c, (void *)coinRound);

    // The pools now hold enough for the load and the settings write, so the
    // allocator diagnostics stay off: every hook on MMS_Alloc / the wstring
    // writer is one more indirect call on the game's hottest path, and the
    // stdout traffic is what makes the save hitch.
    gbMmsFree = 0;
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
