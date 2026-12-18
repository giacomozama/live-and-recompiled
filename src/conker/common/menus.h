#pragma once

#include <array>
#include <cstdint>

#include "core/input.h"

struct X86Context;

// The game's menus (src/conker/game/menus.cpp).
namespace menus {

// settings.toml attract_video: the frontend plays its attract video (frontend\attract.xmv) after two minutes without
// input, as on the console. Off: it never starts. Read each frame
extern bool g_attract;

// settings.toml skip_intro_fmvs: the movies the game plays at launch, before its main menu first runs, are skipped
// as a press of A is (hooks.cpp's 0x1F6C50). The menu's attract video and the match movies are not. Read each frame
extern bool g_skip_intro;

// true while the launch movies are to be skipped: the setting is on and the main menu has not run yet
bool SkipIntro();

// settings.toml bright_menu_hints: a multiplayer menu's page hints ("R Configure" over its list, the page under it)
// drawn as solid as the menu's title, rather than the console's faint flickering strips. Read each frame
extern bool g_bright_hints;

// from keyboard::Pad, before gamepad::Pad: while one of the game's menu lists shows, the cursor over an item moves the
// list's cursor onto it (up or down on the pad), a left click picks it (A) and the wheel steps it; in the pub the wheel
// turns from picture to picture (left and right) and a click picks the one in front
void Pad(int port, input::Pad& pad);

// from mouse::Message, window thread: the wheel turned (120 a notch, away from the player positive), which steps a
// shown list's cursor up or down a notch at a time
// swipe: 0 a wheel, 1 a touch drag up or down, 2 one across (a Chapters page keeps to its scenes for the first, turns its
// page for the second)
void Wheel(int turn, int swipe = 0);

// The multiplayer menus' on-screen keyboard (a profile's name): while it is up, the keyboard types into it (the
// characters its pages have, Enter Create, Escape Cancel, Backspace and the arrows its own keys) and the mouse works
// its keys, the keyboard and mouse no longer drive the pad nor the menu lists. Typing: it is up (any thread; on the
// game thread it also turns the window's text input off once it is gone). Message, from ui::Message on the window
// thread: the keys and characters typed
bool Typing();
void Message(uint32_t msg, uintptr_t wp, intptr_t lp);

// the alien fight with the mech suit on (EndArena's checkpoint 182 running). Any thread
bool InMechSuit();
// the alien fight before the suit is on (checkpoint 181), where the combat button is broken in the original. Any thread
bool AlienNoSuit();

// from single player's pause screen's input, each frame it runs: a click on one of its prompts presses the prompt's
// button
void Paused();

// The screens whose prompts show fixed keys whatever the bindings (PauseKeys), so the prompts have sprites: single
// player's pause screen on its first page (A Quit?, B Resume, Y Options), the quit prompt over it, which keeps those
// prompts on show, the menu lists (the frontend's multiplayer menus, A Select and B Back), every frontend screen (the
// multiplayer character choice among them) and a match's pause menu and its quit prompt while player 1 paused it.
// Game thread
constexpr int kMenuList = 3;
int KeyPage();  // 0 the pause screen, 2 the quit prompt, kMenuList a menu list, -1 none of them
bool PauseScreen();  // the pause screen or its quit prompt
// the key a face button's prompt shows on both (0 A, 1 B, 2 X, 3 Y): Q quits, Escape resumes, E opens Options; 0 for
// X, which has none
int PauseKey(int face);
// the keys that press a face button on the page: PauseKey's on the pause screen; on the quit prompt Space and Enter
// answer with the word lit (A); on a menu list Space selects (A) and Escape or the right mouse button goes back (B). 0 for none
std::array<int, 2> PauseKeys(int page, int face);
// the page's keys take Start's (Enter, A on the quit prompt), so the Start binding is left out there
bool PauseKeysTakeStart(int page);
// the face button's bindings are left out on the page, its keys PauseKeys': all four on the pause screen and its quit
// prompt, A and B on a menu list
bool FaceFixed(int page, int face);
// the quit prompt's keys back to the pause screen, Q and Escape: A answering No (the game's B there resumes the game)
std::array<int, 2> QuitBackKeys();
// the quit prompt's next A answers with this, whichever word is lit (within half a second). Game thread
void AnswerQuit(bool yes);
// from the hook on a UI list's input (0x249ED0): the step, 1 to the next item or -1 to the one before, that takes this
// list's cursor to the word the mouse chose on a dialog (the pause screen's Yes / No, a game's page's Play / Erase or
// Yes / No); 0 with none, the cursor there already, or the list without that word. Game thread
int ListSelect(uint32_t list);

// round a popup's buttons (0x224170, display.cpp), whose clicks and taps press their face button; centred: they are
// drawn 4:3 in the middle of the display. Game thread
void PopupButtons(bool on, bool centred = false);

// from the HUD 0x1C7C60, before it draws a match's HUD (the object at hud) and with 0 after: the player whose HUD it
// is, whose keys the weapon panel's button icons show (ConkerHudQuad). Game thread
void HudPlayer(uint32_t hud);

// 0x1C9DF0, from the HUD 0x1C7C60: one of its prompts of A ("exit" on a vehicle), the button's icon with its label to
// the right, drawn by draw (display.cpp's HUD scope round 0x1C9DF0) with the icon and label centred as a pair, and the
// icon as A's key while the HUD's player last used the keyboard (ConkerHudPromptQuad). Game thread
void ActionPrompt(X86Context& ctx, uint8_t* base, void (*draw)(X86Context&, uint8_t*));
// from the text list (display.cpp): an entry made, about to be drawn, and done; the prompts' labels are measured so
void HudTextMade(uint32_t entry);
void HudTextDrawing(uint32_t entry);
void HudTextDrawn();

// from a hook before 0x3D3981, as the text drawing 0x3D3D00 sends a glyph's quad (the four 28-byte vertices at
// 0x807230): each vertex where it lands in the back buffer's pixels; false if it can't be placed. Game thread
bool GlyphScreen(float sx[4], float sy[4]);

// a text of the runtime's own for the game to show, in the language the game picked at boot: a UTF-16 string in guest
// memory, written once per text and language; 0 in Japanese, where the game's own text is to stay. Game thread
uint32_t GameText(const char* en, const char* de, const char* fr, const char* es, const char* it);

// with XBE_SHOW_CLICKABLE set, a rectangle round each place a tap or click does something: the lists' items, the
// Configure hint, the pause screens' and popups' buttons and the Yes / No and Play / Erase words. Drawn by the settings menu's
// frame (ui.cpp), on the render thread
void DrawClickable();

// a rounded outline round the popup button under the cursor (under a finger while it taps). Drawn with DrawClickable's
void DrawPopupHover();

}  // namespace menus
