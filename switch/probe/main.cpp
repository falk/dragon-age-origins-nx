// Phase 2 probe: links the recompiled guest library, checks the function mapping table
// and the weak-hook mechanism, logs through printf and svcOutputDebugString, and exits.
#include <switch.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "build_info.h"
#include "ppc_recomp_shared.h"

namespace
{
    void Line(const char* format, ...)
    {
        char text[256];
        va_list args;
        va_start(args, format);
        vsnprintf(text, sizeof(text), format, args);
        va_end(args);
        printf("%s\n", text);
        svcOutputDebugString(text, strlen(text));
    }

    bool g_overrideCalled;
}

// A strong definition of a generated function (the hook mechanism: GAME_HOOK in
// DAORecomp/kernel/game_build.h defines PPC_FUNC(name) and calls __imp__<name>).
extern "C" PPC_FUNC(__imp__sub_829D4038);
PPC_FUNC(sub_829D4038)
{
    g_overrideCalled = true;
}

int main(int, char**)
{
    consoleInit(nullptr);
    Line("dao-probe: start");

    const PPCFuncMapping* m = DaoBuildDisc.mappings;
    size_t count = 0, nulls = 0, unsorted = 0, outOfCode = 0;
    for (; m[count].guest != 0; ++count)
    {
        if (!m[count].host)
            ++nulls;
        if (count && m[count].guest <= m[count - 1].guest)
            ++unsorted;
        if (m[count].guest < DaoBuildDisc.codeBase || m[count].guest >= DaoBuildDisc.codeBase + DaoBuildDisc.codeSize)
            ++outOfCode;
    }
    Line("dao-probe: image %08X+%X code %08X+%X", DaoBuildDisc.imageBase, DaoBuildDisc.imageSize,
        DaoBuildDisc.codeBase, DaoBuildDisc.codeSize);
    Line("dao-probe: PPCFuncMappings entries=%zu null=%zu unsorted=%zu outside_code=%zu", count, nulls, unsorted, outOfCode);

    // Hook check: the table entry must be the strong override, not the generated body.
    PPCFunc* tableHost = nullptr;
    for (size_t i = 0; i < count; ++i)
        if (m[i].guest == 0x829D4038)
            tableHost = m[i].host;
    const bool hookInTable = tableHost == &sub_829D4038;
    const bool originalDistinct = (PPCFunc*)&__imp__sub_829D4038 != (PPCFunc*)&sub_829D4038;
    // Call it through the table; the override must run (the original would hit stubs/memory).
    if (tableHost)
    {
        PPCContext ctx{};
        tableHost(ctx, nullptr);
    }
    Line("dao-probe: hook table=%s original_distinct=%s override_called=%s", hookInTable ? "override" : "GENERATED",
        originalDistinct ? "yes" : "NO", g_overrideCalled ? "yes" : "NO");

    const bool ok = count > 50000 && !nulls && !unsorted && !outOfCode && hookInTable && originalDistinct && g_overrideCalled;
    Line(ok ? "dao-probe: PASS" : "dao-probe: FAIL");
    Line("Clean exit");
    consoleExit(nullptr);
    return ok ? 0 : 1;
}
