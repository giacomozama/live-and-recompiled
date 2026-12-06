#pragma once

// A multiplayer match's "grenade nearby" indicator (src/conker/game/grenade_alert.cpp): around the centre of each view,
// a grenade icon in the direction of every live grenade close to that view's player.
namespace grenade_alert {

// settings.toml grenade_alert (Multiplayer tab)
extern bool g_enabled;

// from ui::Draw, render thread
void Draw();

}  // namespace grenade_alert
