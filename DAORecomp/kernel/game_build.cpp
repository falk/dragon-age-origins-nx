#include "stdafx.h"
#include "game_build.h"
#include "text.h"

namespace fs = std::filesystem;

namespace dao::kernel
{

    void SelectBuild(const fs::path& gameRoot)
    {
        std::error_code ec;
        const fs::path xexp = UpdateRoot(gameRoot) / "default.xexp";
        const bool installed = fs::is_regular_file(xexp, ec);
        const char* forced = getenv("DAO_BUILD");
        const bool disc = forced && _stricmp(forced, "disc") == 0;
#if DAO_TU6_ONLY
        const int update = installed ? TitleUpdateNumber(xexp) : 0;
        if (!installed)
            LOGE("Game build: this executable was built for Title Update 6/7, but {} is missing", Utf8(xexp));
        else if (!update)
            LOGW("Game build: {} isn't recognized as Title Update 6 or 7; continuing with TU6 build", Utf8(xexp));
        g_build = { update == 7 ? GameVersion::Tu7 : GameVersion::Tu6, DaoBuildTu6 };
        LOGI("Game build: Title Update {} ({})", update ? update : 6, Utf8(UpdateRoot(gameRoot)));
#elif DAO_HAS_TU6
        const int update = installed && !disc ? TitleUpdateNumber(xexp) : 0;
        if (installed && !disc && !update)
        {
            LOGW("Game build: {} isn't Title Update 6's or 7's; running the disc's", Utf8(xexp));
        }
        else if (update)
        {
            g_build = { update == 7 ? GameVersion::Tu7 : GameVersion::Tu6, DaoBuildTu6 };
            LOGI("Game build: Title Update {} ({})", update, Utf8(UpdateRoot(gameRoot)));
            return;
        }
        g_build = { GameVersion::Disc, DaoBuildDisc };
        LOGI("Game build: disc{}", installed && disc ? " (DAO_BUILD=disc)" : "");
#else
        if (installed)
            LOGW("Game build: a title update is installed, but this executable was built without one");
        g_build = { GameVersion::Disc, DaoBuildDisc };
        LOGI("Game build: disc{}", installed && disc ? " (DAO_BUILD=disc)" : "");
#endif
    }
}
