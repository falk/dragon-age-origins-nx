// Diagnostic NRO (Phase 1 of docs/switch-port-plan.md): checks the toolchain and both run
// paths (Ryubing, console) before any game code is linked. Prints and logs the launch mode,
// versions, memory and address-space layout, and whether a 4 GB guest range can be reserved
// (the size DAO's base + guestAddress layout needs). + exits.
#include <switch.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>

namespace
{
    FILE* g_log;

    void Line(const char* format, ...)
    {
        char text[256];
        va_list args;
        va_start(args, format);
        vsnprintf(text, sizeof(text), format, args);
        va_end(args);
        printf("%s\n", text);
        svcOutputDebugString(text, strlen(text)); // reaches Ryubing's log (and a debugger)
        if (g_log)
        {
            fprintf(g_log, "%s\n", text);
            fflush(g_log);
        }
    }

    uint64_t Info(InfoType type)
    {
        uint64_t value = 0;
        return R_SUCCEEDED(svcGetInfo(&value, type, CUR_PROCESS_HANDLE, 0)) ? value : 0;
    }

    void Region(const char* name, InfoType address, InfoType size)
    {
        const uint64_t start = Info(address);
        const uint64_t bytes = Info(size);
        Line("%-6s 0x%010lx-0x%010lx (%lu MB)", name, start, start + bytes, bytes >> 20);
    }

    void ProbeGuestReservation()
    {
        // 4 GB guest space; the function-pointer slots after the image come on top later.
        constexpr size_t kGuestSize = 0x100000000;
        virtmemLock();
        void* base = virtmemFindAslr(kGuestSize, 0x10000);
        VirtmemReservation* reservation = base ? virtmemAddReservation(base, kGuestSize) : nullptr;
        virtmemUnlock();
        Line("4 GB guest reservation: %s at %p", reservation ? "ok" : "FAILED", base);
        if (reservation)
        {
            virtmemLock();
            virtmemRemoveReservation(reservation);
            virtmemUnlock();
        }
    }
}

int main(int argc, char** argv)
{
    consoleInit(nullptr);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    const bool sdLog = argc > 1 && strncmp(argv[1], "DAO_SD_LOG=", 11) == 0
        ? strcmp(argv[1], "DAO_SD_LOG=1") == 0 : DAO_SD_LOG_DEFAULT;
    if (sdLog)
    {
        fsdevMountSdmc();
        mkdir("sdmc:/switch/dao-diag", 0777);
        g_log = fopen("sdmc:/switch/dao-diag/diag.log", "w");
    }

    const uint32_t hos = hosversionGet();
    Line("DAO Switch diagnostic 0.1.0 (libnx %s)", LIBNX_PACKAGE);
    Line("HOS %u.%u.%u, %s", HOSVER_MAJOR(hos), HOSVER_MINOR(hos), HOSVER_MICRO(hos),
         envIsNso() ? "NSO" : "NRO");
    const AppletType applet = appletGetAppletType();
    Line("Launch: %s (applet type %d)",
         applet == AppletType_Application || applet == AppletType_SystemApplication ? "title takeover"
                                                                                   : "applet mode",
         int(applet));
    Line("Memory: %lu MB total, %lu MB used", Info(InfoType_TotalMemorySize) >> 20,
         Info(InfoType_UsedMemorySize) >> 20);
    Region("Alias", InfoType_AliasRegionAddress, InfoType_AliasRegionSize);
    Region("Heap", InfoType_HeapRegionAddress, InfoType_HeapRegionSize);
    Region("ASLR", InfoType_AslrRegionAddress, InfoType_AslrRegionSize);
    Region("Stack", InfoType_StackRegionAddress, InfoType_StackRegionSize);
    ProbeGuestReservation();
    Line("Press + to exit.");

    while (appletMainLoop())
    {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus)
            break;
        consoleUpdate(nullptr);
    }

    Line("Clean exit.");
    if (g_log)
        fclose(g_log);
    if (sdLog)
        fsdevUnmountAll();
    consoleExit(nullptr);
    return 0;
}
