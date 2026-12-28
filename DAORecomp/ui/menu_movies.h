#pragma once
// The game's menu movies with our additions (menu_movies.cpp): each is written to
// userdata/generated and served at the movie's override path. They return false
// (the menu stays the game's) if the movie can't be patched.

namespace dao::ui
{
    // optionsmenu.gfx with the Graphics tab (graphics_tab.as).
    bool InstallOptionsMovie();

    // mainmenu.gfx (the START menu) with Photo Mode and Cheats rows below
    // Achievements (pause_menu.as).
    bool InstallPauseMenuMovie();

#ifdef __SWITCH__
    // atl_shared_dxt5_dat.xml with the face buttons' pictures swapped, so the letters
    // match the console's (Y west, X north, A east, B south).
    bool InstallSwitchButtonArt();
#endif
}
