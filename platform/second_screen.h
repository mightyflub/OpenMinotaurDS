// Second built-in display (for example the AYN Thor's lower screen) on Android.
// The Java side (SecondScreen.java) owns a Presentation window there; this
// module renders into its surface with the app's current GL context and
// collects its touches. Everything here is a no-op on other platforms or when
// no second display is present.
#pragma once
struct SDL_Window;

#include <functional>
#include <vector>

namespace mino::second_screen {

struct Touch {
    enum Phase { Down, Move, Up } phase;
    int id;
    float x, y; // 0..1 across the second screen
};

// Desktop only: if MINO_SECOND_SCREEN=WIDTHxHEIGHT is set, open a second window
// that stands in for the lower screen (for development and screenshots).
void initDesktop(SDL_Window *mainWindow);
void shutdownDesktop();

// True while the second display has a surface to draw into.
bool available();

// Size of the second display's surface in pixels (false when unavailable).
bool size(int *width, int *height);

// Makes the second surface current with the app's GL context, calls draw with
// its size in pixels (default framebuffer bound, viewport set), presents it and
// restores the main window's surface. Returns false when nothing was drawn.
bool present(const std::function<void(int width, int height)> &draw);

// Touches received on the second display since the last call.
std::vector<Touch> takeTouches();

// Draws a framebuffer colour texture (origin bottom-left) into rectangle
// x, y, w, h of a width x height target, with y measured from the top. The
// rectangle may extend past the edges.
void drawTextureRect(unsigned texture, int width, int height, int x, int y, int w, int h);

} // namespace mino::second_screen
