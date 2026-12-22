// The drawn view's projection between the ground and the screen, for TWIN STICK's aim.
#pragma once

#include "types.hpp"

class Sprite;

namespace PortView
{
// Before a game draw, once the camera is where the frame shows it.
void BeginDraw();

// The last frame's projection between the ground at height z and the screen, in the game's screen pixels.
void GroundToScreen(f32 x, f32 y, f32 z, f32* pX, f32* pY);
void ScreenToGround(f32 x, f32 y, f32 z, f32* pX, f32* pY);

// The layer of the map's draw (MapRenderer::Draw, 1 to 7) the sprite is drawn in: its height's, on a slope the one above,
// after the slope's own blocks. What it leaves on the ground or in the air there belongs in the same one.
s32 LayerOf(const Sprite* pSprite);
} // namespace PortView
