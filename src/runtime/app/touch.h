#pragma once
// The on-screen controller (touch.cpp): Android's, drawn over the game while no controller drives the first player
// and the menu is shut. Elsewhere it is never shown and these do nothing.
#include <cstdint>

namespace input {
struct Pad;
}

namespace touch {

// the camera thumb is a right stick (centred where it landed) instead of a drag that turns the camera by the distance it
// moves. Hidden for now: no setting reads or writes it, so it stays off
extern bool g_analog_look;
// settings.toml touch_southpaw: the layout mirrored, the movement stick on the right and the buttons on the left
extern bool g_southpaw;
// settings.toml touch_gyro: 0 none, 1 turning the phone aims the camera while a weapon is aimed (a sight, a scope), 2 it turns
// the camera the rest of the time too
extern uint32_t g_gyro_mode;
// settings.toml touch_gyro_sensitivity: how far the camera turns for the phone's turn, in percent (100 turns it as far)
extern uint32_t g_gyro_sens;
// settings.toml touch_phone_vibration: the game's rumble shakes the phone while the on-screen controller drives the port,
// whatever the gamepad rumble setting says
extern bool g_phone_vibration;

void Init();  // window thread, after input::Init
// window thread, each SDL event: the fingers. True when the menu button was tapped, for the caller to open the menu
// While a frontend screen shows (SetMenuQuery) the controller is gone but for the menu button: a drag steps the menu as
// the scroll wheel does (wheel gets the turn, 120 a notch, away from the player positive; horizontal when the drag went across) and a tap clicks (Pointer).
bool Handle(const void* sdl_event, int& wheel, bool& horizontal);
// the game's: true while a frontend screen shows. Any thread
void SetMenuQuery(bool (*query)());
// the game's: true while the F1 menu is up, which hides the controls even where it does not hold the game (a match). Any thread
void SetHostMenuQuery(bool (*query)());
// the game's: while the controller is gone and only taps read, 1 over a movie (a tap presses A, which skips it), 2 over a
// load; 0 otherwise. Any thread
void SetCoverQuery(int (*query)());
// the game's: true while Back asks to quit (the frontend's row of pictures) rather than going back a page. Any thread
void SetBackQuery(bool (*query)());
// the game's: true while a multiplayer match runs, the only place Black and White are used. Any thread
void SetMatchQuery(bool (*query)());
// the game's: where the camera thumb's drag goes, as the counts of a mouse's motion (x right, y down), whole counts
// each call. Called on the window thread, with the controller's lock held: the sink must take no lock that calls back
void SetLookSink(void (*sink)(int, int));
// the game's: true while a melee weapon (bat, sword) is in hand, where a single tap on the right half is a swing. Any thread
void SetMeleeQuery(bool (*query)());
// the game's: true in combat mode with a melee weapon: a tap on the right half swings it and RT is not Duck. Any thread
void SetMeleeCombatQuery(bool (*query)());
// the game's: true while a reloadable gun is up (combat mode with one), when Reload is drawn. Any thread
void SetGunQuery(bool (*query)());
// the game's: true in combat mode with a ranged weapon, where RT fires and the Duck corner is not drawn. Any thread
void SetRangedQuery(bool (*query)());
// the game's: true while the first player aims a weapon that fires on a single tap (the slingshot, the knives, the bazooka): the camera thumb's tap is the shot, on the lift. Any thread
void SetAimQuery(bool (*query)());
// the game's: true in a context-sensitive mode B leaves (the slingshot, the knives, the stationary bazooka, the hypnotist's watch), where Combat is a lightbulb with a bar through it. Any thread
void SetToggleQuery(bool (*query)());
// the game's: true while the first player stands on a context-sensitive B button pad, where Combat (B) is drawn as a lightbulb. Any thread
void SetPadQuery(bool (*query)());
// the game's: true while the first player drives a tank, where Combat is the aim button (RS click, a crosshair) and a pinch does nothing. Any thread
void SetTankQuery(bool (*query)());
// the game's: true during the fight with the alien, where Combat is a shield that presses LT (the parry) and a pinch does nothing. Any thread
void SetAlienQuery(bool (*query)());
// the game's: true in the lava race (level 50, "VolcanoRace", which holds only the race), where Duck and Combat are not drawn. Any thread
void SetRaceQuery(bool (*query)());
// the game's: true while the first player rolls the controllable barrel (Haunted Barrel Roll), where Duck and Combat are not drawn. Any thread
void SetBarrelQuery(bool (*query)());
// the game's: true where it takes no combat press (the fight with the alien before the suit is on), so Combat is not drawn. Any thread
void SetNoCombatQuery(bool (*query)());
// the game's: 0 while the first player is not swimming, 1 on the water's surface where he can dive, where Combat (B) is a down arrow,
// 2 under it, where Jump and Combat give way to an up arrow (B) over a down arrow (A), 3 on a surface he cannot dive from, where Combat
// is gone. Any thread
void SetSwimQuery(int (*query)());
void SetAirQuery(bool (*query)());
// the game's: true while the first player's match camera is zoomed in (a sniper's scope), where the camera thumb drags the camera
// (a match's thumb is otherwise a right stick). Any thread
void SetScopeQuery(bool (*query)());
// the game's: a match's wheel of this kind (0 the items, X; 1 the weapon's modes, LT; 2 the weapons, Y): how many items it lists
// and which one is chosen (an index, -1 none). A button held for a moment shows its items as a column of buttons above it. Any thread
void SetWheelQuery(int (*count)(int kind, int& selected));
// the game's: what the first player of a match sits in: 0 nothing (on foot), 1 the steed (the Thopter), where only the middle one of
// the three bottom buttons (the weapon mode, LT) is drawn, with the steed's weapon picture, 2 any other vehicle, where none is. Any thread
void SetVehicleQuery(int (*query)());
// the game's: a match's first player's class can change posture (the Crouch button is drawn only then). Any thread
void SetPostureQuery(bool (*query)());
// the game's: a match's first player's class has the Zoom button. Any thread
void SetZoomQuery(bool (*query)());
// the game's: 1 a press of Jump would open the sky jockey's parachute (in the air, past the minimum fall), so Jump shows a parachute;
// 2 the parachute is out, which nothing closes early: Jump is bare and inert; 0 otherwise. Any thread
void SetChuteQuery(int (*query)());
// the game's: the first player's vehicle can only be left by the ejection (an aircraft in the air): the Use button is an Eject button
// that holds B (a hold of half a second ejects). Any thread
void SetEjectQuery(bool (*query)());
// the game's: choose a wheel's index'th item. Any thread
void SetWheelSelect(void (*select)(int kind, int index));
// a match's controls follow the player's profile scheme: the pad buttons that jump, reload and zoom (a pad bit below 8, the
// stick clicks LS 6 and RS 7, else 8 plus the analog index: A 8, B 9, X 10, Y 11), and whether the sticks are swapped
// (the southpaw schemes: move on the right stick)
struct MatchControls {
    int jump = 8, reload = 10, zoom = 7;
    bool southpaw = false;
};
void SetMatchControlsQuery(void (*query)(MatchControls&));
// the game's: 1 where the photo button shows (single player in play), 2 in photo mode, else 0; toggle asks it on or off.
// Any thread
void SetPhotoQuery(int (*query)(), void (*toggle)());
// window thread or game thread: a tap's point in the window's points while the menu's click holds it, down for its
// first moments. False when there is none
bool Pointer(float& x, float& y, bool& down);
// The last finger on a frontend screen, for a list that scrolls with it: serial counts the landings (0 none yet), down while
// the finger is, vertical from its first move mostly up or down, past once it has gone beyond a tap's reach, dy how far from where it landed (of the window's height,
// down positive), speed how fast it was going as it lifted (heights a second, 0 for one that had stopped). Any thread
struct MenuDrag {
    uint32_t serial = 0;
    bool down = false, vertical = false, past = false;
    float dy = 0, speed = 0;
};
MenuDrag Drag();
// window thread: Android's back button: does what the top left button does now (Back or the door on a frontend screen,
// Pause in play). False while the controller is hidden, when the key goes on as Escape
bool BackPressed();
// any thread: a connected controller's real input; hides the controls a touch brought back
void ControllerUsed();
// window thread: a real keyboard or mouse was used; hides the controls until a finger lands
void OtherUsed();
// any thread: true while the on-screen controller drives the port
bool Active(int port);
// game thread: the game's rumble (motor speeds, 0..65535) on the phone's vibrator while the controller drives the port
void Rumble(int port, uint16_t left, uint16_t right);
// render thread, inside the overlay's ImGui frame
void Draw();

// a finger's drag on the menu has turned into a page scroll (main_sdl.cpp holds the press back from ImGui until the finger
// has lifted or moved past a small slop); the menu's page follows it (TouchScroll)
void SetFingerScroll(bool on);
bool FingerScrolling();
// two fingers are down on a menu: they scroll the list under them (a nested list, not the page), and press nothing
void SetTwoFingers(bool on);
bool TwoFingers();
// a scrollbar the menu drew this frame (screen pixels): a finger that lands in it presses at once and drags the bar, as
// the page scroll would otherwise take its vertical drag
void SetGrabRect(float x0, float y0, float x1, float y1);
bool InGrabRect(float x, float y);
// any thread: the controller's report into the first player's, when it is shown
void Merge(int port, input::Pad& pad);

}  // namespace touch
