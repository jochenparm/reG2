#include "frame3d.hpp"
#include "frame_loop.hpp"
#include "lights.hpp"
#include "Light.hpp"

#include "frame_lights.hpp"
#include "models3d_draw.hpp"
#include "ped_looks.hpp"
#include "../../port/compat/src/port_platform.hpp"
#include "debug3d.hpp"
#include "settings.hpp"
// reG2-3D (docs-3d/PLAN-GTA2-RECOMPILED.md): GORE's BIGGER POOLS (port/src/gore.cpp)
#include "../../port/src/gore.hpp"
// reG2-3D (docs-3d/PLAN-GTA2-RECOMPILED.md): CAMERA DISTANCE, DISTANCE AT SPEED and LOOK AHEAD (port/src/cameraextras.cpp)
#include "../../port/src/cameraextras.hpp"
// reG2-3D (docs-3d/PLAN-GTA2-RECOMPILED.md): WEATHER's fog wisps in the 3D view (port/src/weather.cpp)
#include "../../port/src/weather.hpp"
// reG2-3D (turn 626): the shared effect particle layer (PortParticles).
#include "../../port/src/particles.hpp"
// reG2-3D (docs-3d/PLAN-GTA2-RECOMPILED.md): the RADIO DIAL's knob takes the right stick (port/src/radio_dial.cpp)
#include "../../port/src/radio_dial.hpp"
#include "lighting3d.hpp"
#include "options3d.hpp"

#include "models3d.hpp"
#include "pass3d.hpp"
#include "world3d.hpp"
#include "world3d_capture.hpp"
#include "tdsprites_api.hpp"

#include "world3d_bake.hpp"
#include "testapi.hpp"

#include "../port/src/pause_menu.hpp"
// reG2-3D (docs-3d/PLAN-GTA2-FRONTEND-FIX.md): the loading screen's frames stay out of the top-down lighting pass.
#include "../../port/src/loading.hpp"
#include "Camera.hpp"
#include "Game.hpp"
#include "Player.hpp"
#include "TextureCache.hpp"
#include "block_face.hpp"
#include "gtx_0x106C.hpp"
#include "day_night.hpp"
#include "ObjectDefinitions.hpp"
#include "Object_5C.hpp"
#include "Cranes.hpp"
#include "ObjectPool.hpp"
#include "enums.hpp"
#include "char_anim_state_more.hpp"
#include "objects_more.hpp"
#include "map_0x370.hpp"
#include "sprite.hpp"
#include "Weapon.hpp"
#include "Particle_4C.hpp"
#include "ParticleManager.hpp"
#include "Pool.hpp"
// reG2-3D: the car door states the 3D doors open on
#include "car_door_state.hpp"
#include "winmain.hpp"
#include "root_sound.hpp"

#include <SDL3/SDL.h>

// The window the port created (settings.cpp): relative mouse mode needs it.
SDL_Window* port_MainSDLWindow();

// The port's log only exists for a crash report, so this module keeps its own: reG2-3d.log next to the executable
// (the same place the engine's reG2.log goes), which is where a report of "the 3D view does not work" can be read
// from after a run started outside a shell. Not in the game's data folder: that folder is read-only to the port, as
// it is to the game's own install, and the port chdirs into it at start-up.
FILE* port_3dLogFile();

// The selftest's report is a host path, not a game path: the port's fopen redirect would look for a drive path
// that does not exist yet under the game's data folder, and a new file has none.
#undef fopen

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <map>
#include <deque>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <stdlib.h>
#include <string.h>

// The 3D provider's listener is set from here (the TPP camera, see UpdateSoundListener); declared rather than
// included so the compat header's own typedefs stay out of this translation unit's way.
void Miles3D_SetListenerPose(bool active, float x, float y, float height, float fx, float fy, float fz, float ux,
                             float uy, float uz);
bool port_Sound3DSpatial();

namespace PortFrame3D
{
// The 2D <-> 3D view change's sprite -> model change (defined with the veil below): declared here for the static
// props placed from the object pool before that point. The card's own fade out goes first, the model's fade in
// follows it after a short gap (ViewTransitionSpriteFade / ViewTransitionModelBlend).
float ViewTransitionModelBlend();
float ViewTransitionSpriteFade();

// Opened on first use, so a run that never touches the 3D view leaves no file behind.
FILE* port_3dLogFile()
{
    static FILE* sFile;
    static bool sTried;
    if (!sTried)
    {
        sTried = true;
        char path[1024];
        snprintf(path, sizeof(path), "%s", "reG2-3d.log");
        if (const char* pBase = SDL_GetBasePath())
        {
            snprintf(path, sizeof(path), "%sreG2-3d.log", pBase);
        }
        sFile = fopen(path, "w");
        if (!sFile)
        {
            // A read-only or missing executable folder: the temporary folder still leaves the report reachable.
            const char* pTemp = getenv("TMPDIR");
            snprintf(path, sizeof(path), "%s/reG2-3d.log", pTemp && *pTemp ? pTemp : "/tmp");
            sFile = fopen(path, "w");
        }
    }
    return sFile;
}

namespace
{
bool sLoaded;
bool sTried;

// The cars are already in cells; a ped's scale is read from the sprite it stands in for (ReadPedLook).
const float kCarScale = 1.0f;

// How far from the character the level's own lights are gathered for the 3D view, in cells: the distance a street
// lamp is drawn at. The sixty-four best of them end up in the shader, so a bigger area costs the shading nothing and
// only makes the lamps further down the street reach the picture (160 cells covers the whole camera range).
const s32 kLightReach = 220;

// The sun's box in the top-down view, in cells: the game's own camera shows about a dozen cells, plus a margin for
// a tall wall that casts its shadow in from just outside. It is the 3D view's near cascade box on purpose
// (PortPass3D::kNearShadowExtent): both views shadow their surroundings out of one box at one map size, which is
// what makes a shadow the same sharpness whichever view draws it. See PortPass3D::SetShadowExtent.
const float kTopDownShadowExtent = 32.0f;

// Ang16 counts 1440 steps to the turn; the rest of the port works in radians.
const float kAng16ToRadians = 6.28318530718f / 1440.0f;

// Framed against the reference: the body fills about half the screen, head at the middle and feet near the bottom.
// The ped is 0.40 cells tall and the vertical field of view is 1.05 rad, so that takes 0.70 of distance and an aim at
// head height (kFocusHeight 0.40) — measured, not guessed: at 0.70 / -0.10 the head lands at 50 % and the feet at 96 %.
// Solved against the reference shot (a GTA III frame: head at half the screen, feet at the bottom edge) and then
// raised the aim so the crosshair — which the game draws at the exact centre of the screen — clears the head: at
// 0.55 / 0.31 the head sat at 0.49, right under the reticle. 0.63 of distance and an aim at 0.37 put the head at
// 0.57 and the feet at 0.99: the whole body below the centre, feet on the bottom edge.
// The player's body is the same size as the pedestrians around him: the game draws its own player sprite at the
// same 0.25 cells a civilian's is drawn at (PedReferenceHeight), so making the model any smaller only put a man in
// the street who was a head shorter than the NPCs next to him. kPlayerScale stays as the one place that would make
// the player a different size, and it is 1.0.
const float kPlayerScale = 1.0f;
const float kCameraDistance = 0.78f;
const float kDefaultPitch = -0.06f;
const float kMinPitch = -0.95f;
const float kMaxPitch = 0.85f;
// Where the camera aims on the body: its head. It was 0.5 — ten centimetres above the head of a 0.40-tall body — and
// that put the whole figure in the bottom third of the frame.
// Where the camera aims on the body: the chest. It was 0.5 — well above the head of the 0.315-tall body the renderer
// actually draws — and that put the whole figure in the bottom third of the frame.
const float kFocusHeight = 0.46f;
const float kFieldOfView = 1.05f;  // radians, vertical
const float kMouseYaw = 0.0032f;
// How quickly the chase camera closes the angle to the car's heading (seconds; exponential).
const float kChaseFollowTau = 0.18f;
// How quickly the camera extras' speed (0 parked .. 1 top) follows the car's velocity.
const float kChaseSpeedTau = 0.20f;
const float kMousePitch = 0.0026f;
// The gamepad's right stick turns the TPP camera: radians per frame at full deflection, and the landing the gamepad
// needs before a resting stick stops the turn.
const float kPadYaw = 0.045f;
const float kPadPitch = 0.030f;
const float kPadDead = 0.16f;
// The tank's camera: its hull and turret fill the frame at the on-foot aim, hiding the crosshair. The eye is raised
// by the tank lift and looks a little further down over the vehicle.
const float kTankFocusLift = 0.85f;
const float kTankPitch = -0.20f;
bool sInTank;
float sFocusLift; // how far PresentTpp has raised the focus over a tall vehicle
// The height of the road under the focus.
float RoadUnder(const PortPass3D::Vec3& focus)
{
    return focus.mZ - kFocusHeight - sFocusLift;
}
// The camera is a spring arm on the requested view ray: it sits behind the character and simply shortens when
// the level gets in the way (a wall, a slope, a block), down to whatever is clear in front of the obstacle. It
// does not swing around the character or tilt the view on its own — a wall behind the character only brings the
// camera closer to his back, the way a third-person camera is expected to behave. The clearance ellipsoid is only
// the eye's own small margin so it stays outside a wall the player is standing against; the near plane is very
// short (0.05 cells, pass3d.cpp) and ProjectWorld clips true view depth, so a close eye still shows the body
// instead of cutting it away or smearing geometry that is behind the eye.
const float kCameraWallRadius = 0.06f;
const float kCameraVerticalRadius = 0.08f;
const float kCameraStep = 0.03f;
// A boom shorter than this would sit inside the character's own back (the face full of his shoulder, which reads as
// first person). When the level allows no such boom at the player's own pitch, the camera looks for the nearest
// pitch that does — up over the character when a wall stands behind him, flatter under a ceiling — the way GTA III's
// chase camera does (Cam.cpp: Process_FollowPedWithMouse). The search is a bisection, so the answer moves
// continuously as the obstruction does, and the offset is eased in and out on top of it: no snapping between angles.
const float kCameraMinBoom = 0.32f;
const float kCameraLiftMax = 1.60f; // radians the camera may rise over the character (clamped at -1.50)
const float kCameraDuckMax = 0.70f; // radians it may flatten under a ceiling
const float kCameraDuckLimit = 0.10f; // ...and it never goes past level: below the chest is the road
// Radians the boom's yaw may slide off the player's along a wall it grazes (see BestBoomYaw): the grazing angle a
// wall running beside the view asks for is a few hundredths of a radian, so the cap is only there to stop a wall
// the view points at straight on from turning the camera away.
const float kCameraYawNudgeMax = 0.12f;
const float kCameraLiftIn = 0.06f;  // seconds, the pitch offset growing (something got in the way)
const float kCameraLiftOut = 0.24f; // seconds, easing back to the player's own pitch
const float kCameraBoomIn = 0.05f;  // seconds, the boom shortening
const float kCameraBoomOut = 0.30f; // seconds, the boom growing back
// Turn 625: the bonnet view in a vehicle. Under a bridge deck (a low ceiling over the road) the chase boom behind the
// car has no room, and the spring arm's shortening left the eye inside the car — the car vanished and only the road
// ahead showed. When the free height above the road is under kBonnetHeadroom, or the boom behind is squeezed closer
// than kCarChaseMinBoom, the eye slides forward over the car to a point over the bonnet, just above the car's body there,
// and looks ahead like a hood camera; it slides back behind the car once the way is clear.
const float kBonnetHeadroom = 1.25f;  // cells of free height under a ceiling that put the camera on the bonnet
const float kBonnetForward = 0.28f;   // the eye ahead of the car's centre: over the bonnet, behind its front
const float kBonnetLift = 0.06f;      // clearance over the car's body at that point (the bonnet)
const float kBonnetMinRise = 0.24f;   // the eye at least this far above the road
const float kBonnetTauIn = 0.08f;     // seconds, the eye sliding to the bonnet
const float kBonnetTauOut = 0.18f;    // seconds, sliding back to the chase view
const float kCarChaseMinBoom = 0.90f; // a vehicle boom shorter than this sits in the car: the bonnet view instead
// The underside of a flat lid with no wall on any side (a bridge deck, an elevated road plane) is its slab, the same
// thickness the bake gives a road plane (world3d_bake.cpp, kSlabThickness); the space under it is open.
const float kLidSlabThickness = 0.10f;
float sCameraDistanceNow = kCameraDistance;

float sYaw;
// The view the camera is actually drawn with: `sYaw`/`sPitch` are where the mouse has put it, and these follow them
// over a fraction of a second (see BuildCamera). The aim and the movement frame read the same smoothed angle, so what
// the player shoots at is what he sees.
float sViewYaw, sViewPitch;
bool sViewReady;
// How far the boom's own yaw is turned off the player's to slide along a wall that grazes it (see BestBoomYaw). The
// aim and the movement frame read it through CameraYaw(), so what the player shoots at stays what he sees.
float sYawFit;
// REG2_3D_API's own camera overrides: a script that set them keeps them every frame, over the mouse and over the
// environment, until it clears them. See ApiCommand.
bool sApiCamera;
float sApiYaw, sApiPitch, sApiDistance;
// In a vehicle the mouse orbits the camera around the car instead of turning it: this is that angle from the car's
// own heading, and it drifts back to zero while driving (the camera settles behind the car as in San Andreas).
float sOrbit;
bool sChasing;
float sChaseTop = 0.50f; // the player's car roof above the road, for the bonnet view (turn 625)
float sBonnetTop = 0.24f; // the car's own body at the bonnet point, the bonnet eye sits just above it (turn 625)
float sBonnet;            // 0 the chase boom .. 1 the bonnet view (turn 625)
float sPitch = kDefaultPitch;
// The texture audit's top-down camera: straight above, and not pulled in by the walls around the character — it has
// to see the same roofs the game's own top-down frame shows, even when the character stands indoors.
bool sTopDownAudit;
// The REG2_3D_TOPDOWN3D audit view with no explicit distance: straight down from the game's own top-down camera
// height, with its focal (CurrentTopDownPose) instead of the 3D lens.
bool sTopDownGamePose;
bool sAngleSet;
float sDistance = kCameraDistance;
// In a vehicle the same distance is multiplied: a car is a cell long and the on-foot framing (0.63) puts the camera
// inside the boot. The chase view sits well back — 2.5x — so the whole car is in frame.
float sDistanceScale = 1.0f;
// reG2-3D (docs-3d/PLAN-GTA2-RECOMPILED.md): the chasing car's speed (0 parked .. 1 top), for the camera extras
float sChaseSpeed;
bool sTppOn;
// Turn 486: the top-down (2D) view is drawn by the same 3D pipeline as the 3D view in both back-ends (sTopDown3D) —
// the world pass from the game's own top-down camera (CurrentTopDownPose) with the game's sprites as billboards
// instead of the 3D models, so the two views share one lighting, shadow and post picture. sVkTopDown is the Vulkan
// back-end of that frame (turn 355); RENDERER = OPENGL draws it through the GL 3D passes. On while the view is the
// top-down one (REG2_3D_TD2D=1 keeps the classic 2D game frame); the gameplay, the HUD and TppActive() stay 2D.
bool sTopDown3D;
bool sVkTopDown;
// The test build's forced sprite stand-ins (REG2_3D_SPRITES, REG2_3D_TOPDOWN3D), read once: no models are added
// then, not even the top-down 3D view's shadow casters.
bool sSpritesForced;
// The V key's view change dive (BuildCamera's SwoopCamera): 0 the top-down pose, 1 the third-person camera, and
// which way the clock is running.
const float kSwoopSeconds = 0.60f;
// How the top-down picture sits in 3D: straight down (the game's own top-down is a perspective projection from
// straight above — the "8 - z" in its vertex projection is the height parallax of exactly that camera, not a tilt).
const float kTopDownPitch = -1.5707963f;
// Turn 294: the pose the game's own top-down frame is drawn from, read from the game's camera instead of guessed.
// Camera.cpp's ProjectVert is `w = 1/(mCurPos.mZ + 8 - z)`, `screen = world * mScreenScale.x * w`: a pinhole camera
// `mCurPos.mZ + 8` cells above the ground (z = 0) with the focal `mScreenScale.x` in logical pixels. The height is
// what makes the two pictures the same: a wall h levels tall, r cells off the screen's centre, leans out by
// `r * (1/(H - h) - 1/H)` — with the game's H = 9 that is 0.032 r for a two-level wall, with the 4.8 cells this fork
// used (and no FOV to go with it) 0.106 r, three times the lean of the 2D frame, which is where the "buildings are
// taller in 3D" came from. With H and the focal both taken from the game, a 3D camera straight above draws the 2D
// picture exactly, only the resolution apart.
struct TopDownPose
{
    float mHeight;      // the eye above world z = 0
    float mTanHalfFov;  // tan of half the vertical field of view: (screen height / 2) / focal
};

TopDownPose CurrentTopDownPose()
{
    // The on-foot numbers a hidden run logs as "z 1.00 zoom 0.887 scale 908.75" on a 768-high logical screen, kept
    // for the frame before the game's camera exists.
    TopDownPose pose = {9.0f, 0.4225f};
    if (gViewCamera && gViewCamera->mScreenPxHeight > 0)
    {
        const float scale = gViewCamera->mScreenScale.x.ToFloat();
        const float z = gViewCamera->mCurPos.mZ.ToFloat();
        if (scale > 1.0f && z >= 0.0f)
        {
            pose.mHeight = z + 8.0f;
            pose.mTanHalfFov = static_cast<float>(gViewCamera->mScreenPxHeight) * 0.5f / scale;
        }
        if (getenv("REG2_3D_POSEDBG"))
        {
            static int sCount;
            if ((sCount++ % 60) == 0)
            {
                fprintf(stderr, "[posedbg] screen %dx%d z %.3f scale %.3f zoom %.3f -> height %.2f tan %.4f\n",
                        gViewCamera->mScreenPxWidth, gViewCamera->mScreenPxHeight, z, scale,
                        gViewCamera->mCurPos.mZoom.ToFloat(), pose.mHeight, pose.mTanHalfFov);
            }
        }
    }
    return pose;
}
// The yaw of that camera that puts the map north up. In this handedness the camera's own yaw 0 looks along +y
// (south), so the pose that matches the 2D frame (north up, +x to the right) is looking down with yaw = pi — the
// same angle the generic basis gives a hair off the vertical. Both ends of the swoop are in that convention, so the
// picture never rolls 180 degrees the moment the camera leaves the straight-down pose.
const float kTopDownYaw = 3.1415927f;
float sSwoop = 1.0f;
int sSwoopDir;
// The view change's screen veil (ViewTransitionVeil): a short light burst and radial blur over the final picture
// that hides the swap between the 2D frame and the 3D models. It peaks on the frame the picture swaps and fades over
// kVeilAfterSeconds; on the climb back to the top-down view it also builds up over the last kVeilBeforeSpan of the
// dive, so the cut into the 2D frame lands under it as well.
const float kVeilAfterSeconds = 0.45f;
const float kVeilBeforeSpan = 0.30f;
float sVeilAfter;
// Where in the swoop the picture changes from the game's sprites to the 3D models, and how much of the swoop on
// either side of it the screen's defocus (ViewTransitionBlur) takes to come in and go. Turn 513 cut the sprites to
// the models on one frame under the blur; that frame still read as one picture gone and the next one there. Turn
// 603 staggers the change over three steps of the swoop: the game-sprite card fades out first
// (ViewTransitionSpriteFade) while it still lies flat in the map plane (models_sprite.vert.glsl's `lying` holds to
// swoop 0.33), a short gap with neither body follows — the defocus peaks on it — and the 3D model fades in after
// the gap (ViewTransitionModelBlend). The card and the model are never both on screen at once, so no body is
// drawn twice; the stagger is a dissolve out and an arrival, not a cross-fade.
const float kSwapSpriteOutStart = 0.22f;
const float kSwapSpriteOutEnd = 0.32f;
const float kSwapModelInStart = 0.35f;
const float kSwapModelInEnd = 0.45f;
const float kSwapBlurCentre = 0.335f;
const float kBlurSpan = 0.25f;
// Set by the V key: the camera takes the player's own facing the moment the view changes, instead of the angle it
// was left at by an earlier turn of the mouse or by the chase of a car he no longer drives.
bool sSnapYaw;
// Last view choice: the menu option, the V key, or REG2_3D_TPP for a scripted run. -1 before the first poll.
int sView3DOn = -1;
bool sToggleInit;
// The point the camera looks at (the player's position, or the cell REG2_3D_CAMAT named), kept so the
// debug overlay can show where a screenshot was taken.
float sFocus[3];
bool sFocusValid;
bool sWorldBaked;
bool sWorldFailed;
bool sReportedModelFailure;

// The lamp shadow tiles (PortPass3D atlas) are cached across frames: a slot's tile is only redrawn when its light
// moved or a dynamic caster inside the pool changed (PortModels3DDraw::ShadowCasterHash). The world is static, so
// a lamp with no moving car or body near it keeps its tile from the frame it was first drawn.
struct LampShadowTileCache
{
    float mX, mY, mZ;
    unsigned int mHash;
    bool mValid;
};
LampShadowTileCache sLampTileCache[PortPass3D::kLampShadowSlots];

void InvalidateLampShadowTiles()
{
    for (int i = 0; i < PortPass3D::kLampShadowSlots; i++)
    {
        sLampTileCache[i].mValid = false;
    }
}

// The scripted self test: REG2_3D_SELFTEST names a file of "x y [z] [frames]" waypoints; the run ends on the last.
struct Waypoint
{
    float mX, mY, mZ;
    int mFrames;
};
Waypoint sWaypoints[128];
int sWaypointCount;
int sWaypoint;
int sFrameInWaypoint;
bool sScripted;
bool sScriptParsed;
int sFramesDrawn;
int sComposites;
int sInstances;
int sSpritesHidden;
FILE* sReport;

float ToF(Fix16 v)
{
    return v.mValue / 16384.0f;
}

// Where the 3D view should stand this sprite: the map's own ground, minus the kerb when the sprite is on a road cell
// (the carriageway is drawn lower, and nobody should float above it). The camera's focus uses the same value, so the
// camera never drifts away from the feet it frames.
float SpriteZ(const Sprite* p)
{
    const float z = ToF(p->mZpos);
    const float drop = PortWorldBake::KerbDrop();
    if (drop <= 0.0f)
    {
        return z;
    }
    const int cellX = static_cast<int>(floorf(ToF(p->mXy.x)));
    const int cellY = static_cast<int>(floorf(ToF(p->mXy.y)));
    const int level = static_cast<int>(lroundf(z)) - 1;
    return PortWorldBake::RoadCell(cellX, cellY, level) ? z - drop : z;
}

// The floor under a street lamp, for the lamp's shadow cone (pass3d.cpp): lamps stand at different heights in the
// map (0.5 to 2.5 cells over the road), and the cone has to cover the whole light pool at that height.
static float LampGroundZ(float x, float y)
{
    if (!gMap_0x370)
    {
        return 0.0f;
    }
    return gMap_0x370->FindGroundZForCoord(Fix16(x), Fix16(y)).ToFloat();
}

// The height of the body the camera follows. The lowest ground is at 1, but the game puts a drowned player and a sunk
// car to 0 until he is back (Char, Car::DestroyWhileSinking): the view then stays where they went down.
float FollowedZ(const Sprite* p)
{
    static float sLast;
    if (p->mZpos >= Fix16(1))
    {
        sLast = SpriteZ(p);
    }
    return sLast;
}

// The map's trees: the bake replaced the foliage blocks (canopy lids and sloped crown walls) with these positions,
// so each one stands on the ground as a tree model instead of a picture. Static, so it carries only a turn and a
// scale; the draw culls it by its own bounds and the shadow passes let it cast a shadow like every other model.
void AddMapTreeModels()
{
    if (PortModels3DDraw::SpritesInsteadOfModels())
    {
        return;
    }
    int treeCount = 0;
    const PortWorld3D::MapTree* pTrees = PortWorld3D::GetMapTrees(&treeCount);
    if (!pTrees || treeCount <= 0)
    {
        return;
    }
    const int treeModel = PortModels3D::FindTree(0);
    if (treeModel < 0)
    {
        return;
    }
    for (int i = 0; i < treeCount; i++)
    {
        PortModels3DDraw::Add(treeModel, pTrees[i].mX, pTrees[i].mY, pTrees[i].mZ, pTrees[i].mScale,
                              pTrees[i].mAngle);
    }
}

// stderr, and the port's log: the lines that explain whether the 3D view came up belong in both.
void LogLine(const char* pFormat, ...)
{
    char text[512];
    va_list args;
    va_start(args, pFormat);
    vsnprintf(text, sizeof(text), pFormat, args);
    va_end(args);
    fprintf(stderr, "%s", text);
    FILE* pFile = port_3dLogFile();
    if (pFile && text[0])
    {
        fputs(text, pFile);
        fflush(pFile);
    }
}

// A game texture's palette: the 565 words the level stores, then the RGBA copy the game's own uploader makes next to
// them, then the raw values. Only the RGBA copy is read, and the raw one tells "black" from "not expanded yet".
struct PalEntry
{
    u16 m565[512];
    unsigned int mRgba[2][256];
    unsigned int mRaw[256];
};

std::vector<unsigned int> sTilePixels;

// world3d asks for one tile's pixels at a time, and keeps its pointer only until its own glTexImage2D returns. The
// key is the game's own STexture — the very object the draw would have sampled.
bool LoadTilePixels(const void* pKey, PortWorld3D::TileSource* pOut)
{
    const STexture* pTexture = static_cast<const STexture*>(pKey);
    if (!pTexture || !pTexture->field_14_original_pixel_data_ptr || !pTexture->field_18_pPaltData)
    {
        return false;
    }
    const int width = pTexture->field_E_width;
    const int height = pTexture->field_10_height;
    if (width <= 0 || height <= 0 || width > 256 || height > 256)
    {
        return false;
    }
    const PalEntry* pPalette = reinterpret_cast<const PalEntry*>(pTexture->field_18_pPaltData);
    sTilePixels.assign(static_cast<size_t>(width) * static_cast<size_t>(height), 0xFF000000u);
    for (int y = 0; y < height; y++)
    {
        // A tile page is 256 pixels wide whatever the tile's own width.
        const u8* pSrc = pTexture->field_14_original_pixel_data_ptr + static_cast<size_t>(y) * 256;
        for (int x = 0; x < width; x++)
        {
            unsigned int colour = pPalette->mRgba[0][pSrc[x]];
            if ((colour & 0xFFFFFFu) == 0 && pPalette->mRaw[pSrc[x]] != 0)
            {
                const unsigned int raw = pPalette->mRaw[pSrc[x]];
                const unsigned int r = (raw >> 11) & 0x1F;
                const unsigned int g = (raw >> 5) & 0x3F;
                const unsigned int b = raw & 0x1F;
                colour = 0xFF000000u | ((r * 255 / 31) << 16) | ((g * 255 / 63) << 8) | (b * 255 / 31);
            }
            // The palette's own alpha is kept: the shader only reads it for the tiles the game draws with a cut-out
            // (lamp posts, fences, scaffolding), which used to come out as solid black.
            sTilePixels[static_cast<size_t>(y) * static_cast<size_t>(width) + x] = colour;
        }
    }
    pOut->mPixels = &sTilePixels[0];
    pOut->mWidth = width;
    pOut->mHeight = height;
    return true;
}

// A sprite's pixels for the stand-in pass, expanded through its palette: alpha is kept, because a sprite's background
// is the hole the quad has to leave. Defined next to SpritePixel, which it uses.

void ParseScript()
{
    sScriptParsed = true;
    const char* pPath = getenv("REG2_3D_SELFTEST");
    if (!pPath)
    {
        return;
    }
    FILE* pFile = fopen(pPath, "r");
    if (!pFile)
    {
        fprintf(stderr, "[selftest] cannot open %s\n", pPath);
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), pFile) && sWaypointCount < 128)
    {
        if (line[0] == '#' || line[0] == '\n')
        {
            continue;
        }
        Waypoint waypoint;
        waypoint.mZ = 1.0f;
        waypoint.mFrames = 30;
        const int got = sscanf(line, "%f %f %f %d", &waypoint.mX, &waypoint.mY, &waypoint.mZ, &waypoint.mFrames);
        if (got >= 2)
        {
            sWaypoints[sWaypointCount++] = waypoint;
        }
    }
    fclose(pFile);
    char reportPath[512];
    snprintf(reportPath, sizeof(reportPath), "%s.report.txt", pPath);
    sReport = fopen(reportPath, "w");
    sScripted = sWaypointCount > 0;
    if (sReport)
    {
        fprintf(sReport, "reG2-3D self test: %d waypoints\n", sWaypointCount);
    }
    fprintf(stderr, "[selftest] %d waypoints from %s\n", sWaypointCount, pPath);
}

// Puts the drawn player on the current waypoint; the camera follows on its own.
void ApplyWaypoint(Ped* pPed)
{
    if (!pPed || sWaypoint >= sWaypointCount)
    {
        return;
    }
    Sprite* pSprite = pPed->GetSprite();
    if (!pSprite)
    {
        return;
    }
    const Waypoint& waypoint = sWaypoints[sWaypoint];
    // Fix16(s32) shifts by 14, so it wants whole cells, not raw values.
    pSprite->set_xyz_lazy(Fix16(waypoint.mX), Fix16(waypoint.mY), Fix16(waypoint.mZ));
    if (gViewCamera)
    {
        // The game's own camera eases towards its target every frame: moving only where it is now leaves the
        // top-down view behind at the old place for good (and with it the lights the game submits for that view),
        // so the target and the pending target go with it.
        const Fix16 x(waypoint.mX);
        const Fix16 y(waypoint.mY);
        gViewCamera->mCurPos.mX = x;
        gViewCamera->mCurPos.mY = y;
        gViewCamera->mPrevPos.mX = x;
        gViewCamera->mPrevPos.mY = y;
        gViewCamera->mTargetPos.mX = x;
        gViewCamera->mTargetPos.mY = y;
        gViewCamera->mPendingTargetPos.mX = x;
        gViewCamera->mPendingTargetPos.mY = y;
    }
}

// reG2-3D (turn 566): the scripted exits below run from a game frame and never return through main(), so the mixing
// thread they leave behind kept calling AudioCallback / Miles3D_Render while exit() tore the statics down (cores
// 3852625 and 3933583). main() calls port_ShutdownAudio before SDL_Quit; these go through it too.
static void ExitNow(int code)
{
    port_ShutdownAudio();
    exit(code);
}

void AdvanceScript(bool bComposite)
{
    sFramesDrawn++;
    if (const char* pMax = getenv("REG2_3D_MAXFRAMES"))
    {
        const int maxFrames = atoi(pMax);
        if (maxFrames > 0 && sFramesDrawn >= maxFrames)
        {
            fprintf(stderr, "[selftest] frame limit reached: %d frames, %d composites, %d instances\n", sFramesDrawn,
                    sComposites, sInstances);
            ExitNow(0);
        }
    }
    if (bComposite)
    {
        sComposites++;
    }
    if (!sScripted)
    {
        return;
    }
    sFrameInWaypoint++;
    if (sFrameInWaypoint < sWaypoints[sWaypoint].mFrames)
    {
        return;
    }
    if (sReport)
    {
        fprintf(sReport, "waypoint %d (%.1f, %.1f, %.1f): %d frames\n", sWaypoint, sWaypoints[sWaypoint].mX,
                sWaypoints[sWaypoint].mY, sWaypoints[sWaypoint].mZ, sFrameInWaypoint);
        fflush(sReport);
    }
    sFrameInWaypoint = 0;
    sWaypoint++;
    if (sWaypoint >= sWaypointCount)
    {
        if (sReport)
        {
            fprintf(sReport,
                    "done: %d frames drawn, %d composites with 3D, %d model instances, %d sprites hidden, "
                    "%d models loaded, %lld triangles\n",
                    sFramesDrawn, sComposites, sInstances, sSpritesHidden, PortModels3D::Count(),
                    PortModels3D::Triangles());
            fclose(sReport);
            sReport = nullptr;
        }
        fprintf(stderr, "[selftest] done: %d frames, %d composites, %d instances, %d hidden\n", sFramesDrawn, sComposites,
                sInstances, sSpritesHidden);
        ExitNow(0);
    }
}

int sFrameCounter;

// REG2_3D_PROF=1: each pass of the 3D frame timed and the average over 120 frames printed on stderr. The time is the
// driver's: a pass costs what its draws take to issue and, on an immediate-mode driver, to raster too, so the line
// says which pass the frame is spent in rather than guessing from the feature list.
enum ProfSlot
{
    kProfFarShadow,
    kProfNearShadow,
    kProfLampShadow,
    kProfReflection,
    kProfWorld,
    kProfModels,
    kProfPost,
    kProfCompose,
    kProfCount,
};
const char* const kProfNames[kProfCount] = {"far shadow", "near shadow", "lamp shadows", "reflection", "world",
                                            "models", "post", "compose"};
double sProfMs[kProfCount];
// REG2_3D_FRAMELOG=<file>: one line per 3D frame with that frame's own pass times. The [prof] average says where
// the frame goes on average; a stutter is in the frames the average hides, and this is the line that shows them.
FILE* sProfLog;
double sProfFrameMs[kProfCount];
double sProfFramePresentMs;
double sProfFramePeriodMs;
// The frame's own period and the whole of PresentTpp: the difference to the passes above is what the game's 2D
// drawing, the logic step and the swap take, and present minus the passes is the bookkeeping around them.
double sProfPeriodMs;
double sProfPresentMs;
Uint64 sProfLastEntry;
int sProfFrames;
bool sProfOn;
bool sProfTiming;

struct ProfScope
{
    int mSlot;
    Uint64 mStart;
    explicit ProfScope(int slot) : mSlot(slot), mStart(slot >= 0 ? SDL_GetTicksNS() : 0)
    {
    }
    ~ProfScope()
    {
        if (mSlot >= 0)
        {
            const double ms = static_cast<double>(SDL_GetTicksNS() - mStart) * 1e-6;
            sProfMs[mSlot] += ms;
            sProfFrameMs[mSlot] = ms;
        }
    }
};

void ProfLogFrame()
{
    double total = 0.0;
    for (int i = 0; i < kProfCount; i++)
    {
        total += sProfFrameMs[i];
    }
    char line[384];
    int len = snprintf(line, sizeof(line),
                       "[fl] %d period %.2f present %.2f passes %.2f inst %d up %d plan %.2f |", sFrameCounter,
                       sProfFramePeriodMs, sProfFramePresentMs, total, PortModels3DDraw::Count(),
                       PortModels3DDraw::DbgUploads(), PortModels3DDraw::DbgPlanMs());
    for (int i = 0; i < kProfCount && len > 0 && len < static_cast<int>(sizeof(line)); i++)
    {
        len += snprintf(line + len, sizeof(line) - static_cast<size_t>(len), " %s %.2f", kProfNames[i],
                        sProfFrameMs[i]);
        sProfFrameMs[i] = 0.0;
    }
    sProfFramePresentMs = 0.0;
    fprintf(sProfLog, "%s\n", line);
    fflush(sProfLog);
}

void ProfReport()
{
    if (sProfLog)
    {
        ProfLogFrame();
    }
    if (!sProfOn || ++sProfFrames < 120)
    {
        return;
    }
    double total = 0.0;
    for (int i = 0; i < kProfCount; i++)
    {
        total += sProfMs[i];
    }
    char line[512];
    int len = snprintf(line, sizeof(line), "[prof] period %.2f present %.2f | passes %.2f over 120 frames: ",
                       sProfPeriodMs / sProfFrames, sProfPresentMs / sProfFrames, total / sProfFrames);
    for (int i = 0; i < kProfCount && len > 0 && len < static_cast<int>(sizeof(line)); i++)
    {
        len += snprintf(line + len, sizeof(line) - static_cast<size_t>(len), "%s%s %.2f", i ? ", " : "",
                        kProfNames[i], sProfMs[i] / sProfFrames);
        sProfMs[i] = 0.0;
    }
    sProfFrames = 0;
    sProfPeriodMs = 0.0;
    sProfPresentMs = 0.0;
    fprintf(stderr, "%s\n", line);
}

// V switches the view. Read here rather than through the game's controls: it belongs to the port, and the game's key
// state is the frontend's only.
bool PollToggle()
{
    static bool sWasDown;
    if (!sToggleInit)
    {
        sToggleInit = true;
        sSpritesForced = getenv("REG2_3D_SPRITES") != nullptr || getenv("REG2_3D_TOPDOWN3D") != nullptr;
        const char* pEnv = getenv("REG2_3D_TPP");
        if (pEnv && pEnv[0])
        {
            sView3DOn = pEnv[0] == '1' ? 1 : 0;
        }
        else if (getenv("REG2_3D_SELFTEST") || getenv("REG2_3D_TOPDOWN3D"))
        {
            sView3DOn = 1;
        }
        else if (sView3DOn < 0)
        {
            sView3DOn = PortOptions3D::View3DEnabled() ? 1 : 0;
        }
    }
    static const bool sClassic2D = getenv("REG2_3D_TD2D") != nullptr;
    // REG2_3D_NOKEY leaves the key alone: a scripted run that presses other keys would otherwise switch the view too.
    const bool* pKeys = SDL_GetKeyboardState(nullptr);
    // REG2_3D_VKEYAT=<frame>[,<frame>...]: a scripted press of V on those frames, so a headless run exercises the
    // view change (and its camera dive) without a keyboard.
    static int sPressFrames[16];
    static int sPressCount = -1;
    if (sPressCount < 0)
    {
        sPressCount = 0;
        const char* pAt = getenv("REG2_3D_VKEYAT");
        while (pAt && *pAt && sPressCount < 16)
        {
            sPressFrames[sPressCount++] = atoi(pAt);
            const char* pComma = strchr(pAt, ',');
            pAt = pComma ? pComma + 1 : pAt + strlen(pAt);
        }
    }
    bool scripted = false;
    for (int i = 0; i < sPressCount; i++)
    {
        scripted = scripted || sPressFrames[i] == sFrameCounter;
    }
    const bool down = scripted || (!getenv("REG2_3D_NOKEY") && pKeys && pKeys[SDL_SCANCODE_V]);
    if (down && !sWasDown && sSwoopDir == 0)
    {
        if (sView3DOn)
        {
            // The 3D view stays on for the dive back to the top-down pose; its end turns it off (see PresentTpp).
            sSwoopDir = -1;
        }
        else
        {
            sView3DOn = 1;
            PortOptions3D::SetView3DEnabled(true);
            sSwoop = getenv("REG2_3D_NOSWOOP") ? 1.0f : 0.0f;
            sSwoopDir = sSwoop < 1.0f ? 1 : 0;
            sSnapYaw = true;
            // The 2D picture just gave way to the 3D models: cover the cut with the veil.
            sVeilAfter = 1.0f;
            LogLine("[render3d] view: behind the back (3D); models %d, sprite stand-ins %d, world %d, pass %d\n",
                    PortModels3D::Count(), sSpritesForced ? 1 : 0, PortWorld3D::HasGeometry() ? 1 : 0,
                    PortPass3D::Ready() ? 1 : 0);
        }
    }
    sWasDown = down;
    sTppOn = sView3DOn == 1;
    // Turn 486: the top-down view is drawn through the same 3D pipeline as the 3D view (RENDERER = OPENGL through the
    // GL passes, RENDERER = VULKAN through the Vulkan frame, turn 355), with the game's sprites in place of the
    // models; the game's own 2D frame is skipped then (SkipsWorld2D, HideSprite). REG2_3D_TD2D=1 restores the classic
    // 2D top-down frame for an A/B.
    sTopDown3D = !sTppOn && !sClassic2D;
    sVkTopDown = sTopDown3D && PortOptions3D::VulkanRenderer();
    PortModels3DDraw::SetSpritesInsteadOfModels(sSpritesForced || sTopDown3D);
    // Turn 540: the top-down frame's cards are the game's 2D picture: the art's own texels, drawn over the world
    // in the game's order (models3d_draw.cpp: SpriteTextureCrisp, depth test off).
    PortModels3DDraw::SetTopDownSprites(sTopDown3D);
    // Only the Vulkan top-down frame skips the post pass; the GL top-down runs the whole 3D frame like the 3D view.
    PortPass3D::SetTopDownFrame(sVkTopDown);
    // The steering swap that used to sit here is gone: it existed only because the 3D camera built its right vector
    // the other way round and every "the steering is inverted" report was that mirror (see BuildCamera).
    return sTppOn;
}

// ---------------------------------------------------------------------------------------------------------------
// The walking cycle of each body on screen and the map's own light table live here, next to the frame-time and the
// frame counter they need.
// ---------------------------------------------------------------------------------------------------------------

// A pedestrian's gait is a function of the ground it has covered, not of the clock: keyed by the game's own sprite, so
// a body standing still keeps its feet together and one walking swings its legs with the distance it covers. The
// cadence follows that distance with a stride the body's own speed picks from walk to run, so the feet do not slide
// over the road: `swing` is how much of the stride shows and `run` how far the run has taken over from the walk.
struct PedWalk
{
    const void* mKey;
    float mX, mY;
    float mPhase;
    float mSwing;
    float mRun;
    float mSpeed;
    int mLastFrame;
};

// The strides, in cells covered by one full cycle (two steps), and the speeds the blend turns on at. The game's
// characters move in whole sixty-fourths of a cell per logic tick, which is where the three speeds come from: a slow
// walk 0.47 cells a second, a walk 0.94 and a run 1.89 (measured on a street with REG2_3D_GAITDBG=1, which logs the
// speed each body is drawn at). The game's own walk cycle is six sprite frames, one every third tick (33 ms) = 1.67
// cycles a second, and eight frames every second tick = 1.89 a second for the run: a walk of 0.94 is a 0.56 cell
// stride and a run of 1.89 a whole cell, so the feet cover the road they are drawn over. A body barely moving takes
// a short shuffle instead of a long stride on the spot.
const float kPedStrideRest = 0.30f;
const float kPedWalkStride = 0.56f;
const float kPedRunStride = 1.00f;
const float kPedStandSpeed = 0.10f;
const float kPedWalkSpeed = 0.94f;
const float kPedRunSpeed = 1.80f;

float Clamp01(float v)
{
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

// A smoothstep between two speeds: what makes the pose pass through the strides between a walk and a run instead of
// cutting from one to the other at a threshold.
float PedBlend(float speed, float lo, float hi)
{
    const float t = Clamp01((speed - lo) / (hi - lo));
    return t * t * (3.0f - 2.0f * t);
}

PedWalk sPedWalk[192];
float sWalkDt = 1.0f / 60.0f;

// `animState` is the game's own Char_Anim_state: its walk and run cycles keep playing while the body stands still
// (walking into a wall, turning on the spot), and the port needs that state to time a step it cannot measure.
void PedGait(const void* pKey, float x, float y, float dt, float* pPhase, float* pSwing, float* pRun, float* pSpeed,
             int animState)
{
    if (dt <= 0.0f)
    {
        dt = 1.0f / 60.0f;
    }
    PedWalk* pSlot = nullptr;
    int freeSlot = -1;
    for (int i = 0; i < 192; i++)
    {
        if (sPedWalk[i].mKey == pKey && pKey)
        {
            pSlot = &sPedWalk[i];
            break;
        }
        if (freeSlot < 0 && (sPedWalk[i].mKey == nullptr || sFrameCounter - sPedWalk[i].mLastFrame > 120))
        {
            freeSlot = i;
        }
    }
    if (!pSlot)
    {
        const int at = freeSlot >= 0 ? freeSlot : (sFrameCounter % 192);
        pSlot = &sPedWalk[at];
        pSlot->mKey = pKey;
        pSlot->mX = x;
        pSlot->mY = y;
        pSlot->mPhase = 0.0f;
        pSlot->mSwing = 0.0f;
        pSlot->mRun = 0.0f;
        pSlot->mSpeed = 0.0f;
    }
    const float dx = x - pSlot->mX, dy = y - pSlot->mY;
    const float distance = sqrtf(dx * dx + dy * dy);
    pSlot->mX = x;
    pSlot->mY = y;
    pSlot->mLastFrame = sFrameCounter;
    // A body teleports (a respawn, a script) rather than walking: that jump is not a stride.
    if (distance < 1.5f)
    {
        // The speed that drives the blend is smoothed: one slow frame (a turn, a step off a kerb) must not make the
        // body stumble between a walk and a run.
        const float smoothing = Clamp01(dt * 10.0f);
        pSlot->mSpeed += (distance / dt - pSlot->mSpeed) * smoothing;
        float amp = Clamp01((pSlot->mSpeed - kPedStandSpeed) / (kPedWalkSpeed - kPedStandSpeed));
        float run = PedBlend(pSlot->mSpeed, kPedWalkSpeed, kPedRunSpeed);
        // The game keeps a body in its walk or run cycle when it cannot move — walking into a wall, turning on the
        // spot, shuffling in a crowd — and its own sprite goes on flicking through those frames. Timed only from the
        // ground it covers, the 3D body had no cycle at all in that state and stood frozen mid-step, so the game's
        // own state times the step: a walk is eight of its frames of 0.1 s, a run eight of a 1/15 s.
        const bool walkCycle = animState == Char_Anim_state::Walking_0 || animState == Char_Anim_state::Running_1;
        const bool running = animState == Char_Anim_state::Running_1;
        const bool inPlace = walkCycle && amp < 0.35f;
        if (inPlace)
        {
            amp = running ? 0.80f : 0.45f;
            run = running ? 1.0f : 0.0f;
        }
        pSlot->mSwing += (amp - pSlot->mSwing) * smoothing;
        pSlot->mRun += (run - pSlot->mRun) * smoothing;
        const float stride = kPedStrideRest + (kPedWalkStride - kPedStrideRest) * amp +
                             (kPedRunStride - kPedWalkStride) * pSlot->mRun;
        if (inPlace)
        {
            pSlot->mPhase += dt / (running ? 8.0f / 15.0f : 0.8f) * 6.2831853f;
        }
        else
        {
            pSlot->mPhase += distance / stride * 6.2831853f;
        }
    }
    *pPhase = pSlot->mPhase;
    *pSwing = pSlot->mSwing;
    *pRun = pSlot->mRun;
    if (pSpeed)
    {
        *pSpeed = pSlot->mSpeed;
    }
}

// A light kept from frame to frame so it can fade instead of appearing: nothing in a lit street switches on between
// two frames, and a headlight that pops into existence reads as a rendering bug, not as a car arriving.
struct SmoothLight
{
    float mX, mY, mZ;
    float mR, mG, mB;
    float mRange;
    float mCeiling;
    float mDirX, mDirY, mWidth, mBeam;
    float mLevel;
    int mAge;
    bool mActive;
};

const int kSmoothLightCap = 128;
SmoothLight sSmoothLights[kSmoothLightCap];
int sSmoothLightCount;
bool sSmoothReady;

// Eases this frame's lights towards the last frame's: a light that appears starts at zero and rises, one that goes
// away falls to zero before it is dropped. `dt` is the frame time in seconds. The output keeps every active light
// first and only gives the remaining slots to lights that are fading out, so a busy street cannot push a lit lamp
// out of the shader's uniform array for a frame (which read as lights switching on and off).
void SmoothLights(PortPass3D::DynamicLight* pOut, int* pCount, float dt, int capacity)
{
    const int inCount = *pCount;
    const bool first = !sSmoothReady;
    sSmoothReady = true;
    const float rise = dt * 6.0f;
    const float fall = dt * 4.0f;
    bool used[kSmoothLightCap] = {false};
    for (int i = 0; i < inCount && i < capacity; i++)
    {
        const PortPass3D::DynamicLight& light = pOut[i];
        int match = -1;
        float best = 4.0f; // matched within 2 cells: the same lamp, not a neighbour
        for (int j = 0; j < sSmoothLightCount; j++)
        {
            if (used[j])
            {
                continue;
            }
            const float dx = sSmoothLights[j].mX - light.mPos.mX;
            const float dy = sSmoothLights[j].mY - light.mPos.mY;
            const float dz = sSmoothLights[j].mZ - light.mPos.mZ;
            const float d = dx * dx + dy * dy + dz * dz;
            if (d < best)
            {
                best = d;
                match = j;
            }
        }
        if (match < 0)
        {
            if (sSmoothLightCount >= kSmoothLightCap)
            {
                // Reuse the slot closest to gone: a new light wins the free slot over a nearly faded one.
                float lowest = 2.0f;
                for (int j = 0; j < sSmoothLightCount; j++)
                {
                    if (!used[j] && sSmoothLights[j].mLevel < lowest)
                    {
                        lowest = sSmoothLights[j].mLevel;
                        match = j;
                    }
                }
                if (match < 0)
                {
                    continue;
                }
            }
            else
            {
                match = sSmoothLightCount++;
            }
            sSmoothLights[match].mLevel = first ? 1.0f : 0.0f;
            sSmoothLights[match].mAge = 0;
        }
        used[match] = true;
        SmoothLight& kept = sSmoothLights[match];
        kept.mX = light.mPos.mX;
        kept.mY = light.mPos.mY;
        kept.mZ = light.mPos.mZ;
        kept.mR = light.mColour.mX;
        kept.mG = light.mColour.mY;
        kept.mB = light.mColour.mZ;
        kept.mRange = light.mRange;
        kept.mCeiling = light.mCeiling;
        kept.mDirX = light.mDirX, kept.mDirY = light.mDirY;
        kept.mWidth = light.mWidth, kept.mBeam = light.mBeam;
        kept.mAge = 0;
        kept.mActive = true;
        kept.mLevel = kept.mLevel + (1.0f - kept.mLevel) * (rise > 1.0f ? 1.0f : rise);
    }
    for (int j = 0; j < sSmoothLightCount; j++)
    {
        SmoothLight& kept = sSmoothLights[j];
        if (!used[j])
        {
            kept.mActive = false;
            kept.mLevel -= kept.mLevel * (fall > 1.0f ? 1.0f : fall);
            kept.mAge++;
        }
    }
    for (int j = 0; j < sSmoothLightCount; j++)
    {
        if (sSmoothLights[j].mLevel <= 0.02f && sSmoothLights[j].mAge > 2)
        {
            sSmoothLights[j] = sSmoothLights[--sSmoothLightCount];
            j--;
        }
    }
    int out = 0;
    for (int pass = 0; pass < 2 && out < capacity; pass++)
    {
        for (int j = 0; j < sSmoothLightCount && out < capacity; j++)
        {
            const SmoothLight& kept = sSmoothLights[j];
            if ((pass == 0) != kept.mActive)
            {
                continue;
            }
            PortPass3D::DynamicLight& light = pOut[out++];
            light.mPos = {kept.mX, kept.mY, kept.mZ};
            light.mColour = {kept.mR * kept.mLevel, kept.mG * kept.mLevel, kept.mB * kept.mLevel};
            light.mRange = kept.mRange;
            light.mCeiling = kept.mCeiling;
            light.mDirX = kept.mDirX, light.mDirY = kept.mDirY;
            light.mWidth = kept.mWidth, light.mBeam = kept.mBeam;
        }
    }
    *pCount = out;
}

// The sun, from the level's own clock — one continuous curve over the whole 24 hours, not a set of branches.
//
// There used to be a `if (elevation < -0.08) { ...moon...; return; }` in the middle of this: the moment the sun
// dipped that low the direction flipped to the moon, the colour jumped from warm to blue and the ambient with it —
// a visible step at dusk and another at dawn. Everything here is now a blend of three presets (day, dusk, night) by
// smooth weights, and the direction is a blend of the sun's own and the moon's, so there is nothing left to snap.
// How much of the light is daylight this frame (0 at night, 1 at noon), as the curve below computed it. The lamps
// and the headlights are switched by this, not by the light's brightness: at dusk the sun is dim but warm and still
// bright enough to fool a luma test into keeping the cars dark.
float sSunDayWeight = 1.0f;

PortPass3D::Sun SunForState(float hour, const PortDayNight::LevelLighting& light, const PortPass3D::Vec3& centre);

// REG2_3D_DEFDBG=<comma separated object ids>: what the game's own object table says about those models — the sprite
// type and base index, how many frames it has and how large the game thinks it is. An object the level holds no
// instance of (the script crane's parts) exists only in that table, so this is the way to find its art.
void DumpObjectDefinitions()
{
    const char* pList = getenv("REG2_3D_DEFDBG");
    if (!pList || !*pList || !gObjectDefinitions || !gGtx_0x106C)
    {
        return;
    }
    const char* p = pList;
    while (*p)
    {
        char* pEnd = nullptr;
        const long id = strtol(p, &pEnd, 10);
        if (pEnd == p)
        {
            break;
        }
        p = pEnd;
        while (*p == ',' || *p == ' ')
        {
            p++;
        }
        const ObjectDefinition* pDef = gObjectDefinitions->GetObjectDefinition(static_cast<s32>(id));
        if (!pDef)
        {
            fprintf(stderr, "[defdbg] object %ld: no definition\n", id);
            continue;
        }
        const u16 trueIdx = gGtx_0x106C->GetSpriteTrueIndex(pDef->mSpriteType, pDef->mBaseSpriteIdx);
        fprintf(stderr,
                "[defdbg] object %ld: sprite type %d base %d true %d frames %d palette %d remap %d, %.2f x %.2f x %.2f "
                "cells, shadows %d\n",
                id, static_cast<int>(pDef->mSpriteType), static_cast<int>(pDef->mBaseSpriteIdx),
                static_cast<int>(trueIdx), static_cast<int>(pDef->mNumFrames) & 0xFF,
                static_cast<int>(pDef->mPaletteType), static_cast<int>(pDef->mRemap),
                ToF(pDef->mWidth), ToF(pDef->mHeight), ToF(pDef->mDepth),
                static_cast<int>(pDef->mHasShadows));
    }
}

// REG2_3D_POOLDBG=1: every object the level actually holds, walked from the live sprite list rather than from what
// happens to be in front of the camera. The camera only ever sees a few cells; a bush that is never drawn is still
// in this list, and this is the only way to tell "the level has no bushes" from "the bush is not drawn".
void DumpObjectPool()
{
    static int sObjectCounts[1024];
    static int sSpriteTypes[16];
    memset(sObjectCounts, 0, sizeof(sObjectCounts));
    memset(sSpriteTypes, 0, sizeof(sSpriteTypes));
    int total = 0;
    if (!gObject_5C)
    {
        fprintf(stderr, "[pooldbg] no object manager\n");
        return;
    }
    // Every object pool, not the object manager's own list: that one only holds the definitions the game marks as
    // "listed" (the ones it has to trim), and it was empty in a street full of objects.
    for (Object* pObject = gObject_2C_Pool ? gObject_2C_Pool->GetFirstUsed() : NULL; pObject; pObject = pObject->mpNext)
    {
        total++;
        const int idx = pObject->mModel;
        if (idx >= 0 && idx < 1024)
        {
            sObjectCounts[idx]++;
        }
        if (pObject->mSprite)
        {
            const int type = static_cast<int>(pObject->mSprite->mSpriteTypeEnum);
            if (type >= 0 && type < 16)
            {
                sSpriteTypes[type]++;
            }
        }
    }
    fprintf(stderr, "[pooldbg] %d sprites in the list; by sprite type:", total);
    for (int i = 0; i < 16; i++)
    {
        if (sSpriteTypes[i])
        {
            fprintf(stderr, " %d:%d", i, sSpriteTypes[i]);
        }
    }
    fprintf(stderr, "\n[pooldbg] by object idx:");
    for (int i = 0; i < 1024; i++)
    {
        if (sObjectCounts[i])
        {
            fprintf(stderr, " %d:%d", i, sObjectCounts[i]);
        }
    }
    fprintf(stderr, "\n");
    // REG2_3D_POOLDUMP=<csv>: the same objects with where they are and which sprite they show, so a spot seen in a
    // screenshot (a sign, a lamp, a statue) can be found in the level by its sprite instead of walked to.
    if (const char* pDump = getenv("REG2_3D_POOLDUMP"))
    {
        if (*pDump)
        {
            FILE* pFile = fopen(pDump, "w");
            if (pFile)
            {
                fprintf(pFile, "x,y,z,object,sprite_type,sprite_idx,palette,remap\n");
                for (Object* pObject = gObject_2C_Pool ? gObject_2C_Pool->GetFirstUsed() : NULL; pObject;
                     pObject = pObject->mpNext)
                {
                    const Sprite* pS = pObject->mSprite;
                    if (!pS)
                    {
                        continue;
                    }
                    fprintf(pFile, "%.2f,%.2f,%.2f,%d,%d,%d,%d,%d\n", pS->mXy.x.ToFloat(), pS->mXy.y.ToFloat(),
                            pS->mZpos.ToFloat(), static_cast<int>(pObject->mModel),
                            static_cast<int>(pS->mSpriteTypeEnum), static_cast<int>(pS->mTypeSpriteIdx),
                            static_cast<int>(pS->mPaletteType), static_cast<int>(pS->mRemap));
                }
                fclose(pFile);
                fprintf(stderr, "[pooldbg] %d objects -> %s\n", total, pDump);
            }
        }
    }
}

// REG2_3D_SUNDBG=1: the whole 24 hours at half-hour steps, so the cycle can be checked for steps by arithmetic
// instead of by driving around for a day.
void DumpSunCycle()
{
    for (float h = 0.0f; h < 24.0f; h += 0.5f)
    {
        const PortDayNight::LevelLighting light = PortDayNight::LightingAtHour(h);
        const PortPass3D::Sun sun = SunForState(h, light, {0.0f, 0.0f, 0.0f});
        fprintf(stderr,
                "[sundbg] %5.1f dir %+.3f %+.3f %+.3f tint %.3f %.3f %.3f shadeLo %.3f strength %.3f sky %.3f %.3f "
                "%.3f day %.3f ambient %.3f %.3f %.3f lights %.3f\n",
                h, sun.mToSun.mX, sun.mToSun.mY, sun.mToSun.mZ, sun.mColour.mX, sun.mColour.mY, sun.mColour.mZ,
                sun.mShadeLo, sun.mStrength, sun.mSky.mX, sun.mSky.mY, sun.mSky.mZ, sSunDayWeight, sun.mAmbient.mX,
                sun.mAmbient.mY, sun.mAmbient.mZ, light.mLights);
    }
}
// The same weight after the frame-to-frame easing: the lamps follow this one.
float sSunDayWeightEased = 1.0f;

PortPass3D::Sun SunForState(float hour, const PortDayNight::LevelLighting& light, const PortPass3D::Vec3& centre)
{
    (void)centre;
    const float pi = 3.14159265f;
    const float dayAngle = (hour - 6.0f) / 12.0f * pi; // 0 at 06:00, pi at 18:00
    // The sun's path: the azimuth turns from the east (06:00) through the south to the west (18:00), and the
    // elevation rises and falls with the hour. The old vector held a constant north-south tilt and let the height
    // fall off with the sine, so at noon the sun stood at 0.91 and a two-level house threw a shadow shorter than
    // itself (0.45 of its height), which is why the daytime shadows were a thin dark line under the walls while
    // the night's lamp shadows — a perspective map from one block up — read as a real shadow. The curve below puts
    // midday at 0.78 and leaves the afternoon long: 0.80 of the height at 12:00, 1.4 at 15:00, 2.7 at 17:00.
    const float azimuthLen = sqrtf(cosf(dayAngle) * cosf(dayAngle) + 0.45f * 0.45f);
    float sunElevation = 0.20f + 0.58f * sinf(dayAngle);
    sunElevation = sunElevation < 0.02f ? 0.02f : (sunElevation > 0.92f ? 0.92f : sunElevation);
    const float sunFlat = sqrtf(1.0f - sunElevation * sunElevation);
    PortPass3D::Vec3 sunDir = {cosf(dayAngle) / azimuthLen * sunFlat, -0.45f / azimuthLen * sunFlat, sunElevation};
    const float sunLen = sqrtf(sunDir.mX * sunDir.mX + sunDir.mY * sunDir.mY + sunDir.mZ * sunDir.mZ);
    if (sunLen > 1e-4f)
    {
        sunDir.mX /= sunLen;
        sunDir.mY /= sunLen;
        sunDir.mZ /= sunLen;
    }

    // The weights come from the game's own lighting state, not from the sun's elevation: the top-down view is the
    // authority on what time of day it is (it is the one the clock, the options' fixed NOON/DUSK look and the
    // cycle all drive), and reading the same numbers is what keeps the two views in step.
    const float day = light.mDay;
    const float night = 1.0f - day;
    const float dusk = 4.0f * day * night;
    sSunDayWeight = day;

    PortPass3D::Sun sun;
    // The level's own ambient, untouched: this is the number the top-down view multiplies its tiles by, so the 3D
    // view multiplies by it too. A tile at NOON comes out as its art (ambient 1), at night as the dim blue-green the
    // original draws — the same colour in both views, because it is the same number.
    sun.mAmbient = {light.mAmbientR, light.mAmbientG, light.mAmbientB};

    // The sun is only a shape on top of that light: a flat lit surface keeps all of it (Shade measures the shape
    // against a flat surface, so a road or a roof comes out exactly the top-down brightness at any hour), a face
    // turned from the sun and a shadowed face keep `mShadeLo`. It was 0.46 — chosen while the normals were inverted
    // and the whole level sat at the floor, so lowering it only darkened the picture; with the shape working a
    // 0.30 dip is a shadow you see, and 0.70 keeps a shaded street within the top-down view's brightness instead of
    // at half of it. At night, when the level is mostly ambient and lamps, it stays soft so the moon does not carve
    // the picture into halves the 2D view has not.
    // 0.50 by day: a shadowed face keeps half its light, which is a shadow you see from a street rather than the
    // 30 % dip the 0.70 was. Turn 387: the night floor is hardly lifted any more (0.60) and the moon carries its own
    // weight (0.50-0.60, below): with the old 0.66 floor and 0.28-0.42 moon the moon shadow was a 10 % dip, which
    // made a building throw no shadow at all at night. The shade sits on the ambient (sky/moon) term only now (Shade,
    // kSceneFS), so a lamp pool still fills a moon shadow in by its share and the shadow shows where the moon is
    // the light — a wall, a roof, a street between the pools.
    sun.mShadeLo = 0.50f + 0.10f * night;
    // REG2_3D_SHADELO=<0..1>: the shape's floor (a shadowed face, a face turned from the sun), for measuring the
    // brightness against the top-down view with tools/audit_colour.py instead of rebuilding for every value.
    if (const char* pShadeLo = getenv("REG2_3D_SHADELO"))
    {
        const float value = static_cast<float>(atof(pShadeLo));
        if (value > 0.0f && value <= 1.0f)
        {
            sun.mShadeLo = value;
        }
    }

    // The tint of that shape: almost neutral by day, warm at dusk, cold under the moon (luminance about 1, so it
    // tints the light without dimming or lifting the level).
    const PortPass3D::Vec3 dayTint = {1.00f, 0.99f, 0.97f};
    const PortPass3D::Vec3 duskTint = {1.06f, 0.99f, 0.90f};
    const PortPass3D::Vec3 nightTint = {0.90f, 0.95f, 1.04f};
    // Only the low sun around dusk is warm. At full night the street lamps are on (mLight and mDay check) and the
    // light must stay the cold moon tint, not the dusk warmth: the old condition matched midnight too and turned
    // every night face orange against the top-down view's blue night ambient.
    const float lowSun = (light.mLights > 0.5f && day > 0.05f && day < 0.5f) ? 1.0f : 0.0f;
    PortPass3D::Vec3 tint = {nightTint.mX + (dayTint.mX - nightTint.mX) * day,
                             nightTint.mY + (dayTint.mY - nightTint.mY) * day,
                             nightTint.mZ + (dayTint.mZ - nightTint.mZ) * day};
    const float warmMix = dusk * 0.85f + lowSun * 0.55f;
    sun.mColour = {tint.mX + (duskTint.mX - tint.mX) * warmMix, tint.mY + (duskTint.mY - tint.mY) * warmMix,
                   tint.mZ + (duskTint.mZ - tint.mZ) * warmMix};

    // Turn 549: physical ambient global illumination (replaces the turn 329/363 night-only hemisphere). The ambient
    // the shader lights a surface with is a sky/ground irradiance pair weighted by the surface's cosine to each
    // hemisphere and by the baked sky visibility (SceneSkyVisibility, Shade in lighting.glsl):
    //   - the sky dome's light: cool by day, warm amber while the sun is low (sunset), moonlit blue at night;
    //     brightest with the sun high. A roof or an open street takes it whole; a wall half; under a deck nothing.
    //   - the bounce off the sunlit ground: warm, strongest at noon when the sun is high over the streets, almost
    //     gone at night (the lamps carry their own bounce, kLampBounce). A wall and an underside take it whole, a
    //     roof none of it.
    // Both are expressed relative to the level's flat ambient (uAmbientLight multiplies them in the shader), so the
    // level's own night ambient dims them with the picture; mAmbientHemi is the GI weight (REG2_3D_AMBIENTHEMI: 0
    // returns the flat ambient).
    {
        // Turn 654: the by-day sky is 1.26/1.33/1.44 instead of 1.50/1.58/1.72: the GI redistributes the level's
        // flat ambient (a roof or an open street takes the sky, a wall leans to the street's bounce), it should not
        // lift the whole day picture above the top-down one it is built from. Measured at noon, same camera, clear
        // weather (Vulkan default vs the OpenGL renderer, which has the flat ambient only): whole frame
        // 65.6/70.7/65.6 against 72.4/76.1/69.1 at 1.06/1.11/1.21 — too dark; 77.8/82.3/75.7 at the old values —
        // the user's "in the daytime the picture is over-lit". Night and dusk keep their values.
        const PortPass3D::Vec3 nightSky = {1.30f, 1.48f, 1.98f};
        const PortPass3D::Vec3 duskSky = {1.85f, 1.42f, 0.96f};
        const PortPass3D::Vec3 daySky = {1.26f, 1.33f, 1.44f};
        const PortPass3D::Vec3 nightGround = {0.42f, 0.41f, 0.38f};
        const PortPass3D::Vec3 duskGround = {0.98f, 0.74f, 0.46f};
        const PortPass3D::Vec3 dayGround = {0.85f, 0.77f, 0.62f};
        const float skyWarmMix = dusk * 0.85f + lowSun * 0.45f;
        const PortPass3D::Vec3 skyBase = {nightSky.mX + (daySky.mX - nightSky.mX) * day,
                                          nightSky.mY + (daySky.mY - nightSky.mY) * day,
                                          nightSky.mZ + (daySky.mZ - nightSky.mZ) * day};
        const PortPass3D::Vec3 groundBase = {nightGround.mX + (dayGround.mX - nightGround.mX) * day,
                                             nightGround.mY + (dayGround.mY - nightGround.mY) * day,
                                             nightGround.mZ + (dayGround.mZ - nightGround.mZ) * day};
        const PortPass3D::Vec3 sky = {skyBase.mX + (duskSky.mX - skyBase.mX) * skyWarmMix,
                                      skyBase.mY + (duskSky.mY - skyBase.mY) * skyWarmMix,
                                      skyBase.mZ + (duskSky.mZ - skyBase.mZ) * skyWarmMix};
        const PortPass3D::Vec3 ground = {groundBase.mX + (duskGround.mX - groundBase.mX) * warmMix,
                                         groundBase.mY + (duskGround.mY - groundBase.mY) * warmMix,
                                         groundBase.mZ + (duskGround.mZ - groundBase.mZ) * warmMix};
        sun.mAmbientSky = {sky.mX * sun.mColour.mX, sky.mY * sun.mColour.mY, sky.mZ * sun.mColour.mZ};
        sun.mAmbientGround = {ground.mX * sun.mColour.mX, ground.mY * sun.mColour.mY, ground.mZ * sun.mColour.mZ};
        // REG2_3D_AMBIENTHEMI=<scale>: the GI weight (0 returns the flat ambient, 1 full GI, up to 3 to measure).
        static const float sHemiScale = [] {
            const char* pSwitch = getenv("REG2_3D_AMBIENTHEMI");
            const float value = pSwitch && *pSwitch ? static_cast<float>(atof(pSwitch)) : 1.0f;
            return value < 0.0f ? 0.0f : (value > 3.0f ? 3.0f : value);
        }();
        sun.mAmbientHemi = sHemiScale;
    }

    // The sky behind the fog: its own day/night curve, kept close to neutral so it belongs to the same picture as
    // an ambient-lit street.
    const PortPass3D::Vec3 daySky = {0.46f, 0.53f, 0.64f};
    const PortPass3D::Vec3 duskSky = {0.34f, 0.25f, 0.20f};
    const PortPass3D::Vec3 nightSky = {0.030f, 0.038f, 0.060f};
    sun.mSky = {nightSky.mX + (daySky.mX - nightSky.mX) * day,
                nightSky.mY + (daySky.mY - nightSky.mY) * day,
                nightSky.mZ + (daySky.mZ - nightSky.mZ) * day};
    const float skyWarm = dusk * 0.85f + lowSun * 0.45f;
    sun.mSky = {sun.mSky.mX + (duskSky.mX - sun.mSky.mX) * skyWarm,
                sun.mSky.mY + (duskSky.mY - sun.mSky.mY) * skyWarm,
                sun.mSky.mZ + (duskSky.mZ - sun.mSky.mZ) * skyWarm};

    // The direction: the sun while it is the light, the moon at night, blended by the same weight so the shadow
    // never flips. Neither of them goes under, and the sun does not sink to the horizon either: at 18:00 — where the
    // game's clock starts — an elevation of 0.10 put a whole street in the shade of its own buildings and the picture
    // at half the brightness of the top-down view (tools/audit_colour.py). 0.78 is the lowest elevation the sun is
    // held at: tools/suncheck.py showed that under 0.35 a street between ordinary blocks has no sunlit patch at all
    // after noon (the top-down view then showed no shadows because there was no lit road for them to sit next to),
    // while 0.78 leaves 12-18 % of the road in sun at every hour — enough for the building shadow to read against
    // it instead of the whole street sitting at shadeLo. REG2_3D_SUNZ overrides it for measuring.
    static const float sMinSunZ = [] {
        const char* pSwitch = getenv("REG2_3D_SUNZ");
        const float value = pSwitch && *pSwitch ? static_cast<float>(atof(pSwitch)) : 0.62f;
        return value < 0.02f ? 0.02f : (value > 0.9f ? 0.9f : value);
    }();
    PortPass3D::Vec3 sunHeld = sunDir;
    if (sunHeld.mZ < sMinSunZ)
    {
        const float flat = sqrtf(sunHeld.mX * sunHeld.mX + sunHeld.mY * sunHeld.mY);
        if (flat > 1e-4f)
        {
            const float k = sqrtf(1.0f - sMinSunZ * sMinSunZ) / flat;
            sunHeld.mX *= k;
            sunHeld.mY *= k;
            sunHeld.mZ = sMinSunZ;
        }
    }
    // The moon rides opposite the sun and its own height follows the night: low at dusk and dawn, highest at
    // midnight, so its shadow is long in the evening and short at three in the morning.
    const float moonRise = -sinf(dayAngle) > 0.0f ? -sinf(dayAngle) : 0.0f;
    const float moonZ = 0.42f + 0.30f * moonRise;
    PortPass3D::Vec3 moonDir = {-sunDir.mX, -sunDir.mY, moonZ};
    const float moonLen = sqrtf(moonDir.mX * moonDir.mX + moonDir.mY * moonDir.mY + moonDir.mZ * moonDir.mZ);
    moonDir.mX /= moonLen;
    moonDir.mY /= moonLen;
    moonDir.mZ /= moonLen;

    // How strong the directional light is this hour: the sun climbs from 0.60 of its strength at sunrise (its
    // elevation 0.20) to full at noon (0.78). Turn 387: the moon is a real directional light again (0.50-0.60, it
    // rises with the night) — at the old 0.28-0.42 with the 0.66 floor the moon shadow was a 10 % dip and no
    // building cast one at night. The 0.60 floor and the 0.50-0.60 moon make it a 20-24 % dip: a building's
    // shadow reads on the street, without the 36 % drop the first pass of this turn gave (night frames measured
    // 12-16 % darker than before, which took the level too far from the top-down view's own night). The wider PCF
    // kernel of the night (uShadowSoft, pass3d.cpp: 1.8 instead of the old 3.4) and the ambient-only weight in
    // Shade/kSceneFS (a lamp pool fills a moon shadow in by its share) keep it a soft, weighted shadow rather than
    // the noon contrast.
    // SceneSunTerm scales its shape by it, so the same uShadeLo reads as a softer shadow under a low sun or the
    // moon than at midday — the intensity and the shadow's weight both follow the sun's height and the hour.
    const float elevNorm = sunElevation <= 0.20f ? 0.0f : (sunElevation >= 0.78f ? 1.0f : (sunElevation - 0.20f) / 0.58f);
    const float sunStrength = 0.60f + 0.40f * elevNorm;
    const float moonStrength = 0.50f + 0.10f * moonRise;
    sun.mStrength = moonStrength + (sunStrength - moonStrength) * day;
    sun.mToSun = {moonDir.mX + (sunHeld.mX - moonDir.mX) * day,
                  moonDir.mY + (sunHeld.mY - moonDir.mY) * day,
                  moonDir.mZ + (sunHeld.mZ - moonDir.mZ) * day};
    const float toSunLen = sqrtf(sun.mToSun.mX * sun.mToSun.mX + sun.mToSun.mY * sun.mToSun.mY +
                                 sun.mToSun.mZ * sun.mToSun.mZ);
    if (toSunLen > 1e-4f)
    {
        sun.mToSun.mX /= toSunLen;
        sun.mToSun.mY /= toSunLen;
        sun.mToSun.mZ /= toSunLen;
    }
    return sun;
}

bool HasLidTile(const gmp_block_info* pBlock)
{
    return pBlock && (pBlock->mLid & block_face::tile_idx_mask) != 0;
}

// A wall face as the 3D bake builds it (world3d_bake.cpp: wordWall = wall bit set and flat bit clear). Words with
// only a tile index or only the flat bit are not surfaces in this renderer, and treating them as walls made the
// camera avoid empty cells through walls the player can see straight through; the game's own collision uses the
// wall bit, so the camera and the body agree on what is a wall.
bool HasWallTile(u16 word)
{
    return (word & block_face::wall) != 0 && (word & block_face::flat) == 0;
}

// A block the camera may not stand inside: a lid (a solid slab). A gradient slope's solid part is below its
// surface, a partial block occupies only the strip the map draws it in, and a diagonal wall is handled as a face.
bool IsSolidBlock(const gmp_block_info* pBlock)
{
    return pBlock && HasLidTile(pBlock);
}

// A partial block's box inside its cell (the strips MapRenderer draws: 3/8 or 5/8 of a side). Treating the whole cell
// as solid made the camera collapse to the player whenever he stood in one: the game's own collision (GetEffectiveBlock)
// ignores partial blocks, so a cell can hold both the player and one of these strips.
bool PartialBlockBox(const gmp_block_info* pBlock, int x, int y, float* pX0, float* pY0, float* pX1, float* pY1)
{
    const u8 slope = GET_SLOPE_BITS(pBlock->mSlopeType);
    const float a = 0.375f;
    const float b = 0.625f;
    float x0 = static_cast<float>(x), y0 = static_cast<float>(y);
    float x1 = x0 + 1.0f, y1 = y0 + 1.0f;
    switch (slope)
    {
    case PARTIAL_BLOCK_LEFT:
        x1 = x0 + a;
        break;
    case PARTIAL_BLOCK_RIGHT:
        x0 = x0 + b;
        break;
    case PARTIAL_BLOCK_TOP:
        y1 = y0 + a;
        break;
    case PARTIAL_BLOCK_BOTTOM:
        y0 = y0 + b;
        break;
    case PARTIAL_TOP_LEFT_CORNER:
        x1 = x0 + a;
        y1 = y0 + a;
        break;
    case PARTIAL_TOP_RIGHT_CORNER:
        x0 = x0 + b;
        y1 = y0 + a;
        break;
    case PARTIAL_BOTTOM_RIGHT_CORNER:
        x0 = x0 + b;
        y0 = y0 + b;
        break;
    case PARTIAL_BOTTOM_LEFT_CORNER:
        x1 = x0 + a;
        y0 = y0 + b;
        break;
    case PARTIAL_CENTRE_BLOCK:
        x0 = x0 + a;
        x1 = static_cast<float>(x) + b;
        y0 = y0 + a;
        y1 = static_cast<float>(y) + b;
        break;
    default:
        return false;
    }
    *pX0 = x0;
    *pY0 = y0;
    *pX1 = x1;
    *pY1 = y1;
    return true;
}

// The height of a gradient slope's surface at a world point in its cell (the same formula as
// Map_0x370::UpdateZFromSlopeAtCoord, without its scratch globals). The solid part is below this height.
float GradientHeight(const gmp_block_info* pBlock, int x, int y, int z, float px, float py)
{
    const gmp_map_slope* pSlope = &gGmpSlopes[GET_SLOPE_IDX(pBlock->mSlopeType)];
    float position;
    switch (pSlope->mGradientDirection)
    {
    case NORTH_1:
        position = 1.0f - (py - static_cast<float>(y));
        break;
    case SOUTH_2:
        position = py - static_cast<float>(y);
        break;
    case WEST_3:
        position = 1.0f - (px - static_cast<float>(x));
        break;
    case EAST_4:
        position = px - static_cast<float>(x);
        break;
    default:
        return static_cast<float>(z + 1);
    }
    float scale = 0.0f;
    if (pSlope->mGradientSize == SIZE_1)
    {
        scale = 16384.0f / 16384.0f;
    }
    else if (pSlope->mGradientSize == SIZE_2)
    {
        scale = 8168.0f / 16384.0f;
    }
    else if (pSlope->mGradientSize == SIZE_8)
    {
        scale = 2084.0f / 16384.0f;
    }
    float height = static_cast<float>(pSlope->mZposLower.mValue) / 16384.0f + position * scale;
    if (height == 0.0f)
    {
        height = 1.0f / 64.0f;
    }
    return static_cast<float>(z) + height;
}

const gmp_block_info* BlockOrNull(int x, int y, int z)
{
    if (!gMap_0x370 || x < 0 || y < 0 || x > 255 || y > 255 || z < 0 || z > 7)
    {
        return nullptr;
    }
    return gMap_0x370->GetBlockOrNull(static_cast<u8>(x), static_cast<u8>(y), static_cast<u8>(z));
}

float ClampTo(float value, float lo, float hi)
{
    return value < lo ? lo : (value > hi ? hi : value);
}

bool EllipsoidTouches(const PortPass3D::Vec3& p, float qx, float qy, float qz, float rh, float rv)
{
    const float dx = (p.mX - qx) / rh;
    const float dy = (p.mY - qy) / rh;
    const float dz = (p.mZ - qz) / rv;
    return dx * dx + dy * dy + dz * dz < 1.0f;
}

bool SphereTouchesBox(const PortPass3D::Vec3& p, float x0, float y0, float z0, float x1, float y1, float z1,
                      float rh, float rv)
{
    return EllipsoidTouches(p, ClampTo(p.mX, x0, x1), ClampTo(p.mY, y0, y1), ClampTo(p.mZ, z0, z1), rh, rv);
}

bool SphereTouchesWallX(const PortPass3D::Vec3& p, float planeX, float y0, float y1, float z0, float z1, float rh,
                        float rv)
{
    return EllipsoidTouches(p, planeX, ClampTo(p.mY, y0, y1), ClampTo(p.mZ, z0, z1), rh, rv);
}

bool SphereTouchesWallY(const PortPass3D::Vec3& p, float planeY, float x0, float x1, float z0, float z1, float rh,
                        float rv)
{
    return EllipsoidTouches(p, ClampTo(p.mX, x0, x1), planeY, ClampTo(p.mZ, z0, z1), rh, rv);
}

bool SphereTouchesDiagonalWall(const PortPass3D::Vec3& p, float x, float y, float z, u8 slope, float rh, float rv)
{
    const bool upLeft = slope == DIAGONAL_WALL_UP_LEFT || slope == DIAGONAL_WALL_DOWN_RIGHT ||
                        slope == TRIANGULAR_SIDES_DIAGONAL_UP_LEFT ||
                        slope == TRIANGULAR_SIDES_DIAGONAL_DOWN_RIGHT;
    const float ax = x;
    const float ay = upLeft ? y + 1.0f : y;
    const float bx = x + 1.0f;
    const float by = upLeft ? y : y + 1.0f;
    const float vx = bx - ax;
    const float vy = by - ay;
    float t = ((p.mX - ax) * vx + (p.mY - ay) * vy) / (vx * vx + vy * vy);
    t = ClampTo(t, 0.0f, 1.0f);
    const float qx = ax + vx * t;
    const float qy = ay + vy * t;
    return EllipsoidTouches(p, qx, qy, ClampTo(p.mZ, z, z + 1.0f), rh, rv);
}

// Whether the camera sphere at p touches the level's geometry: a block with a lid is a solid cell, and a wall word is
// a wall face on the cell's boundary. Walls live on blocks whose lid is empty (a building's walls above the ground
// level have mLeft/mRight/mTop/mBottom, mLid 0), which is why a test of the lid alone let the eye straight through
// the walls into the building; both sides of every boundary are tested because the face may be stored on either.
bool CameraBlocked(const PortPass3D::Vec3& p, float rh, float rv)
{
    const int x0 = static_cast<int>(floorf(p.mX - rh)) - 1;
    const int x1 = static_cast<int>(floorf(p.mX + rh)) + 1;
    const int y0 = static_cast<int>(floorf(p.mY - rh)) - 1;
    const int y1 = static_cast<int>(floorf(p.mY + rh)) + 1;
    const int z0 = static_cast<int>(floorf(p.mZ - rv)) - 1;
    const int z1 = static_cast<int>(floorf(p.mZ + rv)) + 1;
    for (int z = z0; z <= z1; z++)
    {
        if (z < 0 || z > 7)
        {
            continue;
        }
        for (int y = y0; y <= y1; y++)
        {
            for (int x = x0; x <= x1; x++)
            {
                const gmp_block_info* pBlock = BlockOrNull(x, y, z);
                if (!pBlock)
                {
                    continue;
                }
                const float fx = static_cast<float>(x);
                const float fy = static_cast<float>(y);
                const float fz = static_cast<float>(z);
                const u8 slope = GET_SLOPE_BITS(pBlock->mSlopeType);
                // A gradient ramp is solid only below its own surface: its lid tile gives it a tile like a solid
                // block, and testing the whole cell as a cube made the camera collapse to the player the moment he
                // drove onto a ramp (the eye sits 0.37 above the surface, still under the cell's top). The slope's
                // own height field below is the shape that blocks.
                const bool gradientSlope = IS_GRADIENT_SLOPE(pBlock->mSlopeType) && !IS_AIR_TYPE(pBlock->mSlopeType);
                if (gradientSlope)
                {
                    if (p.mX + rh >= fx && p.mX - rh <= fx + 1.0f && p.mY + rh >= fy && p.mY - rh <= fy + 1.0f)
                    {
                        const float qx = ClampTo(p.mX, fx, fx + 1.0f);
                        const float qy = ClampTo(p.mY, fy, fy + 1.0f);
                        if (p.mZ - rv < GradientHeight(pBlock, x, y, z, qx, qy) + 0.05f)
                        {
                            return true;
                        }
                    }
                    // Its walls (a ramp or a flight of steps between two of them) are still walls: the height field
                    // alone let the eye slip past the wall tile into the inside of the stairs.
                }
                else if (IsSolidBlock(pBlock))
                {
                    // Turn 625: a lid with no wall on any side is a plane, not a box — a street's ground, a bridge
                    // deck, an elevated road plane. Only its slab (the top of the cell, kLidSlabThickness, as the
                    // bake's road slab) is solid; the space under it is open, and a car drives there. Testing the
                    // whole cell as a cube had the eye under a bridge sit inside the deck, and the spring arm
                    // collapsed the camera into the car.
                    const bool partial = IS_PARTIAL_BLOCK(slope);
                    const bool diagonal =
                        slope >= DIAGONAL_WALL_UP_LEFT && slope <= TRIANGULAR_SIDES_DIAGONAL_DOWN_RIGHT;
                    const bool plane = !partial && !diagonal && !HasWallTile(pBlock->mLeft) &&
                                       !HasWallTile(pBlock->mRight) && !HasWallTile(pBlock->mTop) &&
                                       !HasWallTile(pBlock->mBottom);
                    const float bottom = plane ? fz + 1.0f - kLidSlabThickness : fz;
                    if (SphereTouchesBox(p, fx, fy, bottom, fx + 1.0f, fy + 1.0f, fz + 1.0f, rh, rv))
                    {
                        return true;
                    }
                }
                if (IS_PARTIAL_BLOCK(slope))
                {
                    float x0, y0, x1, y1;
                    if (PartialBlockBox(pBlock, x, y, &x0, &y0, &x1, &y1) &&
                        SphereTouchesBox(p, x0, y0, fz, x1, y1, fz + 1.0f, rh, rv))
                    {
                        return true;
                    }
                    continue;
                }
                if (slope >= DIAGONAL_WALL_UP_LEFT && slope <= TRIANGULAR_SIDES_DIAGONAL_DOWN_RIGHT)
                {
                    if (SphereTouchesDiagonalWall(p, fx, fy, fz, slope, rh, rv))
                    {
                        return true;
                    }
                    continue;
                }
                if (HasWallTile(pBlock->mLeft) && SphereTouchesWallX(p, fx, fy, fy + 1.0f, fz, fz + 1.0f, rh, rv))
                {
                    return true;
                }
                if (HasWallTile(pBlock->mRight) && SphereTouchesWallX(p, fx + 1.0f, fy, fy + 1.0f, fz, fz + 1.0f, rh, rv))
                {
                    return true;
                }
                if (HasWallTile(pBlock->mTop) && SphereTouchesWallY(p, fy, fx, fx + 1.0f, fz, fz + 1.0f, rh, rv))
                {
                    return true;
                }
                if (HasWallTile(pBlock->mBottom) &&
                    SphereTouchesWallY(p, fy + 1.0f, fx, fx + 1.0f, fz, fz + 1.0f, rh, rv))
                {
                    return true;
                }
            }
        }
    }
    return false;
}

PortPass3D::Vec3 CameraForward(float yaw, float pitch)
{
    const float cp = cosf(pitch);
    return {sinf(yaw) * cp, cosf(yaw) * cp, sinf(pitch)};
}

// The camera's three axes out of its view angles.
void BuildCameraBasis(float yaw, float pitch, PortPass3D::Camera* pCamera)
{
    PortPass3D::Vec3 fwd = CameraForward(yaw, pitch);
    PortPass3D::Vec3 worldUp = {0.0f, 0.0f, 1.0f};
    // right = worldUp x fwd, not fwd x worldUp. The map is written with +y growing southwards and +x eastwards —
    // the way the game's own top-down frame draws it, +x to the right and +y down — so the world is left-handed
    // against a z-up screen and the usual cross product puts the picture together mirrored: in the top-down view the
    // player drives on the left lane and in the 3D view the same lane is on the right. The audit camera below already
    // named its basis that way; the orbiting camera had it the other way round, and every "the steering is inverted"
    // report was that mirror.
    PortPass3D::Vec3 right = {worldUp.mY * fwd.mZ - worldUp.mZ * fwd.mY, worldUp.mZ * fwd.mX - worldUp.mX * fwd.mZ,
                              worldUp.mX * fwd.mY - worldUp.mY * fwd.mX};
    float rightLen = sqrtf(right.mX * right.mX + right.mY * right.mY + right.mZ * right.mZ);
    if (rightLen > 1e-5f)
    {
        right.mX /= rightLen;
        right.mY /= rightLen;
        right.mZ /= rightLen;
    }
    else
    {
        // Straight down: the cross product vanishes and the basis has to be named instead of derived. It is the
        // *limit* of the cross product as the camera tips towards vertical from above (pitch just above -pi/2), not
        // the other sign: that limit is (-cos yaw, sin yaw, 0), and naming the opposite one made the picture roll
        // 180 degrees the instant the camera left the vertical — the jolt the drop from the top-down view started
        // with. With this sign the top-down pose that puts the map north up (the game's own top-down frame: +x to
        // the right, +y downwards) is yaw = pi (kTopDownYaw), and it is the same pose whether the pitch is exactly
        // -pi/2 or a hair off it.
        right.mX = -cosf(yaw);
        right.mY = sinf(yaw);
        right.mZ = 0.0f;
    }
    PortPass3D::Vec3 up = {fwd.mY * right.mZ - fwd.mZ * right.mY, fwd.mZ * right.mX - fwd.mX * right.mZ,
                           fwd.mX * right.mY - fwd.mY * right.mX};
    if (rightLen <= 1e-5f)
    {
        // fwd x right with fwd straight down and the right above: the same north-up pose the generic branch gives
        // a hair off the vertical, so the two agree through the whole swoop.
        up.mX = sinf(yaw);
        up.mY = cosf(yaw);
        up.mZ = 0.0f;
    }
    pCamera->mFwd = fwd;
    pCamera->mRight = right;
    pCamera->mUp = up;
}

// The ground surface nearest to zRef in one column, within range: a gradient ramp's own height field or the top of a
// solid block (its lid). The camera walks this along its boom to follow ramps, stairs and sloped streets instead of
// treating the ground behind the player as an obstacle. Picking the surface nearest the previous sample follows one
// walkable layer and ignores decks above or floors below it.
bool GroundSurfaceNear(float wx, float wy, float zRef, float range, float* pHeight)
{
    const int x = static_cast<int>(floorf(wx));
    const int y = static_cast<int>(floorf(wy));
    const int zLo = static_cast<int>(floorf(zRef - range));
    const int zHi = static_cast<int>(floorf(zRef + range));
    bool found = false;
    float best = 0.0f;
    float bestGap = 0.0f;
    for (int z = zHi; z >= zLo; z--)
    {
        const gmp_block_info* pBlock = BlockOrNull(x, y, z);
        if (!pBlock)
        {
            continue;
        }
        float surface;
        if (IS_GRADIENT_SLOPE(pBlock->mSlopeType) && !IS_AIR_TYPE(pBlock->mSlopeType))
        {
            surface = GradientHeight(pBlock, x, y, z, wx, wy);
        }
        else if (IsSolidBlock(pBlock))
        {
            surface = static_cast<float>(z + 1);
        }
        else
        {
            continue;
        }
        if (surface < zRef - range || surface > zRef + range)
        {
            continue;
        }
        const float gap = fabsf(surface - zRef);
        if (!found || gap < bestGap)
        {
            found = true;
            best = surface;
            bestGap = gap;
        }
    }
    if (found)
    {
        *pHeight = best;
    }
    return found;
}

// How far the camera eye must rise so the boom clears the ground along its length: the boom is sampled against the
// ground surface near the feet, and the lift at the far end (scaled by the sample fraction along the boom) is the
// largest one any sample needs. Clearance() tests the lifted ray, so a ramp or stair behind the player lifts the
// camera smoothly instead of reading as an obstacle and collapsing the boom.
float BoomTerrainLift(const PortPass3D::Vec3& focus, const PortPass3D::Vec3& fwd, float wanted)
{
    const float fwdH = sqrtf(fwd.mX * fwd.mX + fwd.mY * fwd.mY);
    if (fwdH < 1e-3f || wanted <= 0.05f)
    {
        return 0.0f;
    }
    const float feet = RoadUnder(focus);
    const float margin = kCameraVerticalRadius + 0.10f;
    const float dirX = -fwd.mX / fwdH, dirY = -fwd.mY / fwdH;
    float hPrev = feet, tPrev = 0.0f;
    float lift = 0.0f;
    const int samples = 6;
    for (int i = 1; i <= samples; i++)
    {
        const float t = wanted * static_cast<float>(i) / static_cast<float>(samples);
        const float dist = t * fwdH;
        const float wx = focus.mX + dirX * dist;
        const float wy = focus.mY + dirY * dist;
        const float range = (t - tPrev) * fwdH * 1.2f + 0.35f;
        float h;
        if (!GroundSurfaceNear(wx, wy, hPrev, range, &h))
        {
            break;
        }
        hPrev = h;
        tPrev = t;
        const float rayZ = focus.mZ - fwd.mZ * t;
        const float frac = t / wanted;
        const float need = (h + margin - rayZ) / frac;
        if (need > lift)
        {
            lift = need;
        }
    }
    return ClampTo(lift, 0.0f, 2.0f);
}

// How far the camera may sit from the character before the level gets in the way: the ray back along the view is
// walked in fine steps with the eye's own small ellipsoid, and the first touch ends it. The answer is never longer
// than the requested distance and may be very short (the camera then sits right behind the character's shoulder);
// it never crosses the wall and never gets pushed out past one. The ray is lifted over the walkable ground along the
// boom (see BoomTerrainLift) so a ramp or stair behind the player does not shorten it.
float Clearance(const PortPass3D::Vec3& focus, const PortPass3D::Vec3& fwd, float wanted, float* pLift = nullptr)
{
    const float lift = BoomTerrainLift(focus, fwd, wanted);
    if (pLift)
    {
        *pLift = lift;
    }
    float allowed = 0.02f;
    const int steps = static_cast<int>(ceilf(wanted / kCameraStep));
    for (int i = 1; i <= steps; i++)
    {
        const float t = i == steps ? wanted : static_cast<float>(i) * kCameraStep;
        const float f = wanted > 0.0f ? t / wanted : 0.0f;
        const PortPass3D::Vec3 p = {focus.mX - fwd.mX * t, focus.mY - fwd.mY * t,
                                    focus.mZ - fwd.mZ * t + lift * f};
        if (CameraBlocked(p, kCameraWallRadius, kCameraVerticalRadius))
        {
            break;
        }
        allowed = t;
    }
    return allowed < wanted ? allowed : wanted;
}

// Turn 625: the free height above the road the car stands on, up to the underside of the lowest lid over its cell:
// a bridge deck or elevated road plane (its slab, kLidSlabThickness below the lid), a solid block (its own bottom).
// Open sky gives a large number. The bonnet view (BuildCamera) reads it: a low deck sends the camera over the car.
float CeilingHeadroom(const PortPass3D::Vec3& focus)
{
    if (!gMap_0x370)
    {
        return 100.0f;
    }
    const float ground = RoadUnder(focus);
    const int x = static_cast<int>(floorf(focus.mX));
    const int y = static_cast<int>(floorf(focus.mY));
    // The road is the top of the block below the surface, so the blocks over the car start at the surface's level.
    const int from = static_cast<int>(floorf(ground - 0.001f)) + 1;
    for (int z = from; z <= 7; z++)
    {
        const gmp_block_info* pBlock = BlockOrNull(x, y, z);
        if (!pBlock || !HasLidTile(pBlock))
        {
            continue;
        }
        const u8 slope = GET_SLOPE_BITS(pBlock->mSlopeType);
        const bool plane = (slope == 0 || slope == 0xFC) && !HasWallTile(pBlock->mLeft) &&
                           !HasWallTile(pBlock->mRight) && !HasWallTile(pBlock->mTop) &&
                           !HasWallTile(pBlock->mBottom);
        const float under = static_cast<float>(z) + 1.0f - (plane ? kLidSlabThickness : 1.0f);
        return under - ground;
    }
    return 100.0f;
}

// The pitch the boom is drawn at: the player's own when the level lets a readable boom stand at it, else the
// nearest pitch away from it that does — raised over the character (-, the eye climbs above him: a wall right
// behind) or flattened (+, the eye drops level: a ceiling over him), whichever turn is shorter. The distance to
// the answer is found by bisection, so a wall or a ceiling moving past changes the pitch smoothly instead of
// stepping between fixed angles. The answer is clamped to the steepest pitch the basis can take (a little short
// of straight down).
float BestBoomPitch(const PortPass3D::Vec3& focus, float yaw, float pitch, float wanted)
{
    const float here = Clearance(focus, CameraForward(yaw, pitch), wanted);
    if (here >= kCameraMinBoom)
    {
        return pitch;
    }
    // Both ways out of an obstruction are solved for the offset the level needs: rising over the character (a wall
    // behind) and flattening under a ceiling. The smaller offset wins instead of "the lift whenever it finds
    // anything" — where a passage is tight on both sides the lift's offset grows past the duck's and the answer
    // would step across from one to the other; handing over where the two offsets are equal keeps it continuous.
    bool haveClearing = false;
    float clearingOffset = 0.0f;
    float clearingPitch = pitch;
    float fallbackPitch = pitch;
    float fallbackClear = here;
    auto consider = [&](float dir, float span, bool duck) {
        auto pitchAt = [&](float offset) {
            float p = pitch + dir * offset;
            if (p < -1.50f)
            {
                p = -1.50f;
            }
            if (duck && p > kCameraDuckLimit)
            {
                p = kCameraDuckLimit;
            }
            return p;
        };
        const float farClear = Clearance(focus, CameraForward(yaw, pitchAt(span)), wanted);
        if (farClear < kCameraMinBoom)
        {
            if (farClear > fallbackClear)
            {
                fallbackClear = farClear;
                fallbackPitch = pitchAt(span);
            }
            return;
        }
        float lo = 0.0f;
        float hi = span;
        for (int i = 0; i < 6; i++)
        {
            const float mid = 0.5f * (lo + hi);
            if (Clearance(focus, CameraForward(yaw, pitchAt(mid)), wanted) >= kCameraMinBoom)
            {
                hi = mid;
            }
            else
            {
                lo = mid;
            }
        }
        const float p = pitchAt(hi);
        const float offset = fabsf(p - pitch); // the clamp at -1.50 can make the real turn shorter than hi
        if (!haveClearing || offset < clearingOffset - 1e-4f)
        {
            haveClearing = true;
            clearingOffset = offset;
            clearingPitch = p;
        }
    };
    consider(-1.0f, kCameraLiftMax, false);
    if (pitch < kCameraDuckLimit)
    {
        consider(1.0f, kCameraDuckMax, true);
    }
    return haveClearing ? clearingPitch : fallbackPitch;
}

// The yaw a boom needs when a wall grazes it: the boom runs almost parallel to a wall face, so the distance at
// which the ray touches it moves as 1/sin of the grazing angle — a hair of a turn changes the clearance by half a
// cell and the camera popped in towards the character for it. Turning the boom by the few hundredths of a radian
// the wall asks for puts the length back: the camera slides along the wall. The nudge is only allowed up to
// kCameraYawNudgeMax; a wall the boom points at straight on still ends the boom the old way. Returns the offset
// from the given yaw, 0 when the boom is clear or no nudge helps.
float BestBoomYaw(const PortPass3D::Vec3& focus, float yaw, float pitch, float wanted, float keep)
{
    const float here = Clearance(focus, CameraForward(yaw, pitch), wanted);
    if (here >= keep)
    {
        return 0.0f;
    }
    bool haveClearing = false;
    float clearingAbs = 0.0f;
    float clearingYaw = 0.0f;
    float fallbackYaw = 0.0f;
    float fallbackClear = here;
    for (int side = 0; side < 2; side++)
    {
        const float dir = side == 0 ? -1.0f : 1.0f;
        const float farClear = Clearance(focus, CameraForward(yaw + dir * kCameraYawNudgeMax, pitch), wanted);
        if (farClear < keep)
        {
            if (farClear > fallbackClear)
            {
                fallbackClear = farClear;
                fallbackYaw = dir * kCameraYawNudgeMax;
            }
            continue;
        }
        float lo = 0.0f;
        float hi = kCameraYawNudgeMax;
        for (int i = 0; i < 6; i++)
        {
            const float mid = 0.5f * (lo + hi);
            if (Clearance(focus, CameraForward(yaw + dir * mid, pitch), wanted) >= keep)
            {
                hi = mid;
            }
            else
            {
                lo = mid;
            }
        }
        if (!haveClearing || hi < clearingAbs - 1e-4f)
        {
            haveClearing = true;
            clearingAbs = hi;
            clearingYaw = dir * hi;
        }
    }
    if (haveClearing)
    {
        return clearingYaw;
    }
    // Nothing reaches the length kept: only take the turn when it buys a real gain, so a wall straight ahead does
    // not swing the camera about for a few centimetres.
    return fallbackClear > here + 0.20f ? fallbackYaw : 0.0f;
}

// The surface height under one point, near a reference height: a gradient ramp's own height field, or the lid of a
// flat block at its level. False where the point is not over a solid surface at that height (a hole, a wall face
// above, the far side of a kerb) — the car then keeps the tilt of the ramp it is actually standing on.
bool GroundSurfaceAt(float wx, float wy, float zRef, float* pHeight)
{
    const int x = static_cast<int>(floorf(wx));
    const int y = static_cast<int>(floorf(wy));
    const int base = static_cast<int>(floorf(zRef));
    for (int z = base + 1; z >= base - 1; z--)
    {
        const gmp_block_info* pBlock = BlockOrNull(x, y, z);
        if (!pBlock)
        {
            continue;
        }
        float surface;
        if (IS_GRADIENT_SLOPE(pBlock->mSlopeType) && !IS_AIR_TYPE(pBlock->mSlopeType))
        {
            surface = GradientHeight(pBlock, x, y, z, wx, wy);
        }
        else if (IsSolidBlock(pBlock))
        {
            surface = static_cast<float>(z + 1);
        }
        else
        {
            continue;
        }
        if (surface < zRef - 0.85f || surface > zRef + 0.85f)
        {
            continue;
        }
        *pHeight = surface;
        return true;
    }
    return false;
}

// The slope of the ground a body stands on, in cells of height per cell of ground along +x and +y: read from the
// same height field by finite differences. False on flat ground and where the height field has no answer.
bool GroundGradientAt(float x, float y, float z, float* pGradX, float* pGradY)
{
    float centre;
    if (!GroundSurfaceAt(x, y, z, &centre))
    {
        return false;
    }
    const float step = 0.25f;
    float hx, hy;
    const bool okX = GroundSurfaceAt(x + step, y, centre, &hx);
    const bool okY = GroundSurfaceAt(x, y + step, centre, &hy);
    if (!okX && !okY)
    {
        return false;
    }
    *pGradX = okX ? (hx - centre) / step : 0.0f;
    *pGradY = okY ? (hy - centre) / step : 0.0f;
    return okX || okY;
}

// A car leans with the road it stands on. The game keeps a car's z on the ramp's own height field
// (Car::Create sets it through Map_0x370::UpdateZFromSlopeAtCoord), but a sprite is drawn from above and has no angle
// to tilt, so the 3D body used to keep its level attitude on a ramp and drove up it on its bumper. The lean is the
// plane through the road under the nose, the tail and both flanks — a car half on the ramp and half on the flat street
// therefore tilts by the share of its wheelbase that is on the slope — eased over a few frames so the change of slope
// is a lean and not a step.
struct CarTiltSlot
{
    const void* mKey;
    float mPitch;
    float mRoll;
    int mLastFrame;
};
CarTiltSlot sCarTilt[64];

void CarSlopeTilt(const void* pKey, float x, float y, float z, float angle, float halfLength, float halfWidth,
                  float* pPitch, float* pRoll)
{
    float pitch = 0.0f;
    float roll = 0.0f;
    const float fx = sinf(angle), fy = cosf(angle);
    const float rx = cosf(angle), ry = -sinf(angle);
    float hn = 0.0f, ht = 0.0f, hr = 0.0f, hl = 0.0f;
    const bool okNose = GroundSurfaceAt(x + fx * halfLength, y + fy * halfLength, z, &hn);
    const bool okTail = GroundSurfaceAt(x - fx * halfLength, y - fy * halfLength, z, &ht);
    const bool okRight = GroundSurfaceAt(x + rx * halfWidth, y + ry * halfWidth, z, &hr);
    const bool okLeft = GroundSurfaceAt(x - rx * halfWidth, y - ry * halfWidth, z, &hl);
    if (okNose && okTail)
    {
        pitch = atan2f(hn - ht, 2.0f * halfLength);
    }
    if (okRight && okLeft)
    {
        // The right flank rising is a negative turn about the car's length (the model's own axes, see above).
        roll = -atan2f(hr - hl, 2.0f * halfWidth);
    }
    if (!okNose || !okTail || !okRight || !okLeft)
    {
        // A wheel off the ramp or past its end: the ramp's own gradient at the body fills the half that could not be
        // read from the wheels.
        float gx, gy;
        if (GroundGradientAt(x, y, z, &gx, &gy))
        {
            if (!okNose || !okTail)
            {
                pitch = atanf(gx * fx + gy * fy);
            }
            if (!okRight || !okLeft)
            {
                roll = -atanf(gx * rx + gy * ry);
            }
        }
    }
    CarTiltSlot* pSlot = nullptr;
    int freeSlot = -1;
    for (int i = 0; i < 64; i++)
    {
        if (sCarTilt[i].mKey == pKey && pKey)
        {
            pSlot = &sCarTilt[i];
            break;
        }
        if (freeSlot < 0 && (sCarTilt[i].mKey == nullptr || sFrameCounter - sCarTilt[i].mLastFrame > 120))
        {
            freeSlot = i;
        }
    }
    if (!pSlot)
    {
        pSlot = &sCarTilt[freeSlot >= 0 ? freeSlot : (sFrameCounter % 64)];
        pSlot->mKey = pKey;
        pSlot->mPitch = pitch;
        pSlot->mRoll = roll;
    }
    pSlot->mLastFrame = sFrameCounter;
    // Eased towards the road's own angle: fast enough that a ramp is followed (a fraction of a second), slow enough
    // that the change at a cell boundary does not read as a jolt. Rising tilts ease in at the same rate as falling
    // ones: a ramp is entered and left at the same speed.
    const float k = 1.0f - expf(-sWalkDt / 0.14f);
    pSlot->mPitch += (pitch - pSlot->mPitch) * k;
    pSlot->mRoll += (roll - pSlot->mRoll) * k;
    if (getenv("REG2_3D_TILTDBG"))
    {
        static int sTiltLogs;
        if (sTiltLogs < 40 && (sFrameCounter % 30) == 0)
        {
            sTiltLogs++;
            LogLine("[tiltdbg] f %d at %.2f %.2f z %.2f: nose %d %.3f tail %d %.3f right %d %.3f left %d %.3f -> "
                    "pitch %.3f roll %.3f (smoothed %.3f %.3f)\n",
                    sFrameCounter, x, y, z, okNose ? 1 : 0, hn, okTail ? 1 : 0, ht, okRight ? 1 : 0, hr,
                    okLeft ? 1 : 0, hl, pitch, roll, pSlot->mPitch, pSlot->mRoll);
        }
    }
    *pPitch = pSlot->mPitch;
    *pRoll = pSlot->mRoll;
}

// The camera: behind and above the character, turned by the mouse, with the same yaw as the character's facing.
// The V key's move between the views: the camera starts where the top-down view is — the game's own 2D camera
// pose (its place, height and lens, north up) — and dives down to the character's back, and back up again, so the
// two pictures meet in one move instead of a cut.
// Blends the camera BuildCamera built towards the top-down pose by t (0: the top-down one, 1: unchanged).
void SwoopCamera(const PortPass3D::Vec3& focus, PortPass3D::Camera* pCamera, float t, const TopDownPose& top)
{
    // Smoother than a plain smoothstep: the ease-in and the ease-out are both gentle, so the camera picks up and
    // puts down its speed without the little jolt the two ends of a shorter curve had.
    const float s0 = t * t * (3.0f - 2.0f * t);
    const float e = s0 * s0 * (3.0f - 2.0f * s0) * 0.5f + s0 * 0.5f;
    const PortPass3D::Vec3 targetEye = pCamera->mEye;
    const PortPass3D::Vec3 targetFwd = pCamera->mFwd;
    const float fwdZ = pCamera->mFwd.mZ > 1.0f ? 1.0f : (pCamera->mFwd.mZ < -1.0f ? -1.0f : pCamera->mFwd.mZ);
    const float yaw = atan2f(pCamera->mFwd.mX, pCamera->mFwd.mY);
    const float pitch = asinf(fwdZ);
    // Blended as a swing round the character (yaw, pitch, distance) instead of a straight line between the two eye
    // points: the camera keeps the same distance it will end at all the way down and never bulges out past both.
    const float dx = targetEye.mX - focus.mX;
    const float dy = targetEye.mY - focus.mY;
    const float dz = targetEye.mZ - focus.mZ;
    const float distance = sqrtf(dx * dx + dy * dy + dz * dz);
    // The swing runs with the rest of the move, on the same eased clock: the camera turns while it rises or dives,
    // so the turn reads as one continuous orbit instead of a spin followed by a zoom. It leaves the top-down pose
    // (kTopDownYaw, north up — the 2D frame's own orientation) and lands on the camera's own yaw, taking the short
    // way round; the pose it starts from is the very one the 2D picture has, so the cut into 3D does not turn it.
    float yawDelta = yaw - kTopDownYaw;
    while (yawDelta > 3.14159265f)
    {
        yawDelta -= 6.28318531f;
    }
    while (yawDelta < -3.14159265f)
    {
        yawDelta += 6.28318531f;
    }
    const float y = kTopDownYaw + yawDelta * e;
    const float p = kTopDownPitch + (pitch - kTopDownPitch) * e;
    // The top-down end is the game's own 2D camera (CurrentTopDownPose and gViewCamera->mCurPos): its height, its
    // lens and its place. The place is not the character: in the top-down view the camera leads a car, lags a
    // runner and stops at the map's edge, so the character sits off centre there — the more the faster he moves.
    // Diving straight above him snapped the whole picture sideways by that offset on the first 3D frame, and the
    // climb back landed over him while the top-down frame that follows is drawn from the game's own camera. The
    // pivot therefore starts on the 2D camera's ground point (straight under its eye) and glides to the character's
    // 3D focus, so the dive leaves the top-down picture where it was and the climb ends on the place the next
    // top-down frame is drawn from.
    PortPass3D::Vec3 topPivot = focus;
    if (gViewCamera)
    {
        topPivot.mX = gViewCamera->mCurPos.mX.ToFloat();
        topPivot.mY = gViewCamera->mCurPos.mY.ToFloat();
    }
    const PortPass3D::Vec3 pivot = {topPivot.mX + (focus.mX - topPivot.mX) * e,
                                    topPivot.mY + (focus.mY - topPivot.mY) * e, focus.mZ};
    const float topDistance = top.mHeight - focus.mZ > 0.5f ? top.mHeight - focus.mZ : 0.5f;
    const float d = topDistance + (distance - topDistance) * e;
    const PortPass3D::Vec3 f = CameraForward(y, p);
    pCamera->mEye = {pivot.mX - f.mX * d, pivot.mY - f.mY * d, pivot.mZ - f.mZ * d};
    // The 3D camera BuildCamera built may sit a little off the plain orbit (its eye height is eased and lifted over
    // the ground behind it): carry that difference in from zero, so the dive lands on the very camera the 3D view
    // keeps using on the next frame.
    const float endResidualX = targetEye.mX - (focus.mX - targetFwd.mX * distance);
    const float endResidualY = targetEye.mY - (focus.mY - targetFwd.mY * distance);
    const float endResidualZ = targetEye.mZ - (focus.mZ - targetFwd.mZ * distance);
    pCamera->mEye.mX += endResidualX * e;
    pCamera->mEye.mY += endResidualY * e;
    pCamera->mEye.mZ += endResidualZ * e;
    BuildCameraBasis(y, p, pCamera);
    const float baseTan = tanf(kFieldOfView * 0.5f);
    pCamera->mTanHalfFov = top.mTanHalfFov + (baseTan - top.mTanHalfFov) * e;
    // A little widening of the view mid-dive, which reads as the street opening up under the camera. Squared so the
    // zoom starts and stops at rest like the rest of the move (a plain sine jumped the lens off the 2D picture's
    // zoom on the first frame and stopped it just as abruptly on the last).
    const float pulse = sinf(3.14159265f * t);
    pCamera->mTanHalfFov *= 1.0f + 0.10f * pulse * pulse;
    // The lens' aspect starts at the top-down picture's (the game's view fills the screen with the widescreen
    // projection, the screen's width over its height) and blends to the 3D camera's own; on 16:9 they agree.
    if (gViewCamera && gViewCamera->mScreenPxWidth > 0 && gViewCamera->mScreenPxHeight > 0)
    {
        const float topAspect = static_cast<float>(gViewCamera->mScreenPxWidth) /
                                static_cast<float>(gViewCamera->mScreenPxHeight);
        pCamera->mAspect = topAspect + (pCamera->mAspect - topAspect) * e;
    }
}

// The shortest way from one yaw to another, both in radians.
static float YawDelta(float to, float from)
{
    float d = to - from;
    while (d > 3.14159265f)
    {
        d -= 6.28318531f;
    }
    while (d < -3.14159265f)
    {
        d += 6.28318531f;
    }
    return d;
}

void BuildCamera(const PortPass3D::Vec3& focus, PortPass3D::Camera* pCamera, float aspect)
{
    // The pitch offset the boom's fit works with (see BestBoomPitch): kept across frames so the camera eases out of
    // and back into the player's own view, and dropped when the view snaps (a respawn or a scripted camera).
    static float sFitOffset;
    static bool sFitOffsetReady;
    // The view eases towards where the mouse has put it: the raw mouse yaw moved the whole frame at once and the
    // street swung round in hard steps, which is what made the follow camera read as rough beside the top-down view.
    // A script's own camera (REG2_3D_API) and the audit view snap instead, so a test gets the frame it asked for; a
    // jump of more than half a circle is a teleport or a respawn and snaps too, rather than spinning.
    const float yawGap = fabsf(YawDelta(sYaw, sViewYaw));
    // Half a turn's gap is a respawn or a script's teleport (snap); a quick mouse flick is not — at 0.6 rad it used to
    // snap too, so a fast turn of the camera jumped instead of swinging.
    if (!sViewReady || sApiCamera || sTopDownAudit || yawGap > 2.6f)
    {
        sViewYaw = sYaw;
        sViewPitch = sPitch;
        sViewReady = true;
        sFitOffsetReady = false;
        sYawFit = 0.0f;
        sBonnet = 0.0f;
    }
    else
    {
        // A slow move eases like before; a fast one closes quicker so the view follows a swipe instead of trailing it.
        const float tau = yawGap > 0.30f ? 0.032f : 0.075f;
        const float k = 1.0f - expf(-sWalkDt / tau);
        sViewYaw += YawDelta(sYaw, sViewYaw) * k;
        sViewPitch += (sPitch - sViewPitch) * k;
    }
    const float viewYaw = sViewYaw;
    float pitch = sViewPitch + (sInTank ? kTankPitch : 0.0f);
    // reG2-3D (docs-3d/PLAN-GTA2-RECOMPILED.md): CAMERA DISTANCE and, in a car, DISTANCE AT SPEED lengthen the boom
    const float wanted = sDistance * sDistanceScale * PortCameraExtras::BoomScale(sChaseSpeed);
    float distance = wanted;
    float cameraLift = 0.0f;
    float yawUsed = viewYaw;
    if (!sTopDownAudit && !getenv("REG2_3D_NOCAMCOLLIDE"))
    {
        // Turn 664: the camera keeps the player's own pitch on a ramp or a flight of stairs — the old slope follow
        // (BoomGroundRise: the pitch tilted with the ground the boom stood over) made the view swing up and back by
        // itself on every ramp. The boom's terrain lift (BoomTerrainLift, in Clearance) still raises the eye over
        // ground behind so descending never shortens the boom, and that is all it does.
        // The boom's yaw may slide off the player's along a wall it grazes, so it keeps its length instead of
        // popping in towards the character (see BestBoomYaw). The slide eases in and out like the pitch fit below;
        // the script camera keeps the exact yaw it asked for.
        {
            const float keep = sCameraDistanceNow < wanted ? sCameraDistanceNow : wanted;
            // A script's own camera keeps its exact yaw unless the test asks for the slide (REG2_3D_FITYAW);
            // REG2_3D_NOYAWFIT turns the slide off everywhere (the A/B measurement of a camera run).
            const bool allowYawFit =
                sTppOn && !getenv("REG2_3D_NOYAWFIT") && (!sApiCamera || getenv("REG2_3D_FITYAW") != nullptr);
            const float yawTarget = allowYawFit ? BestBoomYaw(focus, viewYaw, pitch, wanted, keep) : 0.0f;
            const float tau = fabsf(yawTarget) > fabsf(sYawFit) ? kCameraLiftIn : kCameraLiftOut;
            const float k = 1.0f - expf(-sWalkDt / tau);
            sYawFit += (yawTarget - sYawFit) * k;
            if (fabsf(yawTarget - sYawFit) < 0.0006f)
            {
                sYawFit = yawTarget;
            }
        }
        yawUsed = viewYaw + sYawFit;
        // The pitch the boom fits at, and the ease between it and the player's own: something that comes between the
        // eye and the character (a wall behind, a ceiling overhead) swings the camera out of the way quickly, and it
        // comes back to the view the player chose slowly once the way is clear. Nothing here snaps: even a fit that
        // crosses from the lift to the duck eases in over the fast tau, and the clearance just below keeps the eye
        // out of the level meanwhile.
        const float fitPitch = BestBoomPitch(focus, yawUsed, pitch, wanted);
        const float fitOffset = fitPitch - pitch;
        if (!sFitOffsetReady)
        {
            sFitOffset = fitOffset;
            sFitOffsetReady = true;
        }
        else
        {
            const float tau = fabsf(fitOffset) > fabsf(sFitOffset) ? kCameraLiftIn : kCameraLiftOut;
            const float k = 1.0f - expf(-sWalkDt / tau);
            sFitOffset += (fitOffset - sFitOffset) * k;
            if (fabsf(fitOffset - sFitOffset) < 0.0008f)
            {
                sFitOffset = fitOffset;
            }
        }
        pitch += sFitOffset;
        if (pitch < -1.50f)
        {
            pitch = -1.50f;
        }
        // Measured at the yaw and pitch actually drawn (the eased offsets may still be on their way in), so the eye
        // never sits inside the level however quickly an obstruction arrives. The clearance also returns how far the
        // boom had to be lifted over the ground behind (zero on flat ground and gentle slopes).
        distance = Clearance(focus, CameraForward(yawUsed, pitch), wanted, &cameraLift);
    }
    else
    {
        sYawFit = 0.0f;
    }
    BuildCameraBasis(yawUsed, pitch, pCamera);
    // The clearance the boom really has, before the spring arm's easing below: the bonnet view's second trigger.
    const float clearBoom = distance;
    // The spring arm already shortened `distance` to the first obstacle (or kept the requested one when clear).
    // Coming back out is eased so a ramp or a kerb the boom grazed does not snap the camera away; the shortening is
    // eased too (fast), and clamped to what is clear plus the eye's own radius, so the boom cannot lag into a wall
    // but a wall or a ceiling arriving does not jerk the view in one frame either.
    static float sDistanceSmooth;
    static bool sDistanceSmoothReady;
    if (!sDistanceSmoothReady || fabsf(distance - sDistanceSmooth) > 4.0f)
    {
        sDistanceSmooth = distance;
        sDistanceSmoothReady = true;
    }
    else
    {
        const bool shortening = distance < sDistanceSmooth;
        const float tau = shortening ? kCameraBoomIn : kCameraBoomOut;
        const float k = 1.0f - expf(-sWalkDt / tau);
        sDistanceSmooth += (distance - sDistanceSmooth) * k;
        if (shortening && sDistanceSmooth > distance + kCameraWallRadius)
        {
            sDistanceSmooth = distance + kCameraWallRadius;
        }
        if (fabsf(distance - sDistanceSmooth) < 0.0015f)
        {
            sDistanceSmooth = distance;
        }
    }
    distance = sDistanceSmooth;
    sCameraDistanceNow = distance;
    const PortPass3D::Vec3 fwd = pCamera->mFwd;
    float eyeX = focus.mX - fwd.mX * distance;
    float eyeY = focus.mY - fwd.mY * distance;
    const float baseEyeZ = focus.mZ - fwd.mZ * distance;
    // The floor is already part of the clearance sphere; this only guards the top-down audit camera and a rounding
    // edge, and it is small enough not to lift the eye into a ceiling or off the line when the camera is squeezed in.
    const float feet = RoadUnder(focus);
    const float floorZ = feet + 0.06f;
    // Driveways, kerbs and ramps step the character's z by a whole block edge in one frame. The spring arm follows
    // exactly on the ground, but the eye height is eased (time-based, so the same at any frame rate): rising faster
    // than falling, so going up a ramp never lets the camera sink into it, while cresting and coming down does not
    // drop the picture by a step. The terrain lift goes on top un-eased, so the eye cannot lag under the ground the
    // boom was just cleared against.
    static float sEyeZSmooth;
    static bool sEyeZReady;
    if (!sEyeZReady || fabsf(baseEyeZ - sEyeZSmooth) > 2.5f)
    {
        sEyeZSmooth = baseEyeZ;
        sEyeZReady = true;
    }
    else
    {
        const float tau = baseEyeZ > sEyeZSmooth ? 0.03f : 0.10f;
        const float kEye = 1.0f - expf(-sWalkDt / tau);
        sEyeZSmooth += (baseEyeZ - sEyeZSmooth) * kEye;
    }
    const float liftFrac = wanted > 0.0f ? distance / wanted : 0.0f;
    float eyeZ = sEyeZSmooth + cameraLift * liftFrac;
    if (eyeZ < floorZ)
    {
        eyeZ = floorZ;
    }
    // Turn 625: the bonnet view in a vehicle. Under a low deck over the road (a bridge, an elevated road) the chase
    // boom behind the car has no room, and a wall behind squeezes it into the car; instead of the eye sinking into
    // the car the camera slides forward over it to just behind the bonnet, just above the car's body there, looking ahead.
    // The blend eases in fast and back out slowly, so passing under a bridge reads as the camera moving over the car
    // and returning behind it once the deck is behind. It only engages when the bonnet eye fits under the ceiling —
    // a tall vehicle that leaves no room over its own roof keeps the chase view.
    if (sChasing && !sApiCamera && !sTopDownAudit && !sInTank && !getenv("REG2_3D_NOCAMCOLLIDE"))
    {
        const float ground = RoadUnder(focus);
        float rise = sBonnetTop + kBonnetLift;
        if (rise < kBonnetMinRise)
        {
            rise = kBonnetMinRise;
        }
        const float headroom = CeilingHeadroom(focus);
        const bool fits = rise + kCameraVerticalRadius + 0.02f <= headroom;
        bool onBonnet = false;
        if (getenv("REG2_3D_BONNET"))
        {
            onBonnet = true;
        }
        else if (!getenv("REG2_3D_NOBONNET"))
        {
            onBonnet = fits && (headroom < kBonnetHeadroom || clearBoom < kCarChaseMinBoom);
        }
        const float target = onBonnet ? 1.0f : 0.0f;
        const float tau = target > sBonnet ? kBonnetTauIn : kBonnetTauOut;
        const float kB = 1.0f - expf(-sWalkDt / tau);
        sBonnet += (target - sBonnet) * kB;
        if (fabsf(target - sBonnet) < 0.002f)
        {
            sBonnet = target;
        }
        if (sBonnet > 0.0f)
        {
            const float bonnetX = focus.mX + sinf(yawUsed) * kBonnetForward;
            const float bonnetY = focus.mY + cosf(yawUsed) * kBonnetForward;
            const float bonnetZ = ground + rise;
            eyeX += (bonnetX - eyeX) * sBonnet;
            eyeY += (bonnetY - eyeY) * sBonnet;
            eyeZ += (bonnetZ - eyeZ) * sBonnet;
            // Mid-slide the eye is over the car: keep it above the car's own roof, so it passes over a tall cab
            // instead of through it (at the bonnet itself the eye is where the bonnet puts it).
            const float along = (eyeX - focus.mX) * sinf(yawUsed) + (eyeY - focus.mY) * cosf(yawUsed);
            if (along > -0.60f && along < kBonnetForward - 0.02f)
            {
                const float roofClear = ground + sChaseTop + 0.05f;
                const float bonnetZ = ground + rise;
                const float keep = roofClear < bonnetZ ? roofClear : bonnetZ;
                if (eyeZ < keep)
                {
                    eyeZ = keep;
                }
            }
        }
    }
    else
    {
        sBonnet = 0.0f;
    }
    if (sBonnet > 0.0f)
    {
        // The boom's pitch fit (lift / duck) is measured for the chase boom; in the bonnet view the player's own
        // pitch holds (turn 625).
        BuildCameraBasis(yawUsed, pitch + (sViewPitch - pitch) * sBonnet, pCamera);
    }
    pCamera->mEye = {eyeX, eyeY, eyeZ};
    // reG2-3D (docs-3d/PLAN-GTA2-RECOMPILED.md): in a car LOOK AHEAD tilts the view ahead along the view direction
    // with speed. The eye and the boom stay on the car's own centre (where the orbit, the wall clearance and the
    // ramp fit are measured from); only the aim point slides forward, so the frame shows more of the road ahead and
    // the car sits lower in it. Shifting the focus (the boom's pivot) instead made the camera orbit a point in front
    // of the car whenever it drove.
    if (sChasing && !sApiCamera)
    {
        const float lead = PortCameraExtras::LookAheadLead(sChaseSpeed);
        if (lead > 0.0f)
        {
            // In the bonnet view the eye is already ahead of (and lower than) the focus, so the aim point moves
            // forward with it and looks down a fixed gentle angle over the road instead of up at the focus's
            // height (turn 625): the view keeps looking down the road the way the chase look-ahead does.
            const float ahead = lead + kBonnetForward * sBonnet;
            const float aimX = focus.mX + sinf(yawUsed) * ahead - pCamera->mEye.mX;
            const float aimY = focus.mY + cosf(yawUsed) * ahead - pCamera->mEye.mY;
            const float chaseAimZ = focus.mZ - pCamera->mEye.mZ;
            const float bonnetAimZ = -0.07f * (lead + ahead);
            const float aimZ = chaseAimZ + (bonnetAimZ - chaseAimZ) * sBonnet;
            const float aimLen = sqrtf(aimX * aimX + aimY * aimY + aimZ * aimZ);
            if (aimLen > 1e-4f)
            {
                BuildCameraBasis(atan2f(aimX, aimY), asinf(ClampTo(aimZ / aimLen, -1.0f, 1.0f)), pCamera);
            }
        }
    }
    pCamera->mTanHalfFov = tanf(kFieldOfView * 0.5f);
    pCamera->mAspect = aspect;
    pCamera->mValid = true;
}

// Reads the mouse and turns the view. Relative motion: the pointer never leaves the window. REG2_3D_NOMOUSE leaves
// the view where the environment put it, which is the only way a headless check can aim the camera.
void PollMouse(SDL_Window* pWindow)
{
    // The pause menu owns the pointer while it is open: relative mode is left, so the cursor shows and moves over the
    // menu as it does in the frontend (in relative mode SDL locks it to the window and keeps it hidden, so only the
    // keyboard worked in the pause). The view behind no longer turns either (nor from the pad's right stick, which
    // PollMouse reads) and the motion is drained rather than left to pile up, or the first frame after RESUME would
    // snap the camera round by everything the mouse moved in the menu.
    if (PortPauseMenu::IsOpen())
    {
        if (pWindow && SDL_GetWindowRelativeMouseMode(pWindow))
        {
            SDL_SetWindowRelativeMouseMode(pWindow, false);
        }
        float drainX = 0.0f;
        float drainY = 0.0f;
        SDL_GetRelativeMouseState(&drainX, &drainY);
        return;
    }
    // REG2_3D_SPIN=<rad/frame>: a scripted yaw turn for tests, so a headless run exercises every view direction
    // the mouse can reach instead of only the one the spawn angle happens to face.
    if (const char* pSpin = getenv("REG2_3D_SPIN"))
    {
        sYaw += static_cast<float>(atof(pSpin));
        while (sYaw > 6.28318530718f)
        {
            sYaw -= 6.28318530718f;
        }
        while (sYaw < 0.0f)
        {
            sYaw += 6.28318530718f;
        }
    }
    if (getenv("REG2_3D_NOMOUSE"))
    {
        return;
    }
    if (pWindow && !SDL_GetWindowRelativeMouseMode(pWindow))
    {
        SDL_SetWindowRelativeMouseMode(pWindow, true);
        // Coming back from the pause, the switch warps the pointer into the window: that jump is not the player's look.
        float warpX = 0.0f;
        float warpY = 0.0f;
        SDL_GetRelativeMouseState(&warpX, &warpY);
    }
    float dx = 0.0f;
    float dy = 0.0f;
    SDL_GetRelativeMouseState(&dx, &dy);
    // The right stick looks too: in the top-down view the sticks were wired to the reticle only (port_TwinStickInput),
    // so in TPP — where the aim is the camera's own direction — the pad could not turn the view at all. Its axis is
    // read on the pad itself so the mouse and the pad add up instead of one swallowing the other.
    // reG2-3D (docs-3d/PLAN-GTA2-RECOMPILED.md): while the RADIO DIAL is up the right stick turns its knob
    if (SDL_Gamepad* pPad = PortRadioDial::Open() ? NULL : port_ActivePad())
    {
        const float ax = static_cast<float>(SDL_GetGamepadAxis(pPad, SDL_GAMEPAD_AXIS_RIGHTX)) / 32767.0f;
        const float ay = static_cast<float>(SDL_GetGamepadAxis(pPad, SDL_GAMEPAD_AXIS_RIGHTY)) / 32767.0f;
        const float mx = fabsf(ax) > kPadDead ? ax : 0.0f;
        const float my = fabsf(ay) > kPadDead ? ay : 0.0f;
        if (mx != 0.0f || my != 0.0f)
        {
            if (sChasing)
            {
                sOrbit -= mx * kPadYaw * 1.5f;
                sOrbit = sOrbit > 2.8f ? 2.8f : (sOrbit < -2.8f ? -2.8f : sOrbit);
            }
            else
            {
                sYaw -= mx * kPadYaw;
            }
            sPitch -= my * kPadPitch;
        }
    }
    if (dx == 0.0f && dy == 0.0f)
    {
        while (sYaw > 6.28318530718f)
        {
            sYaw -= 6.28318530718f;
        }
        while (sYaw < 0.0f)
        {
            sYaw += 6.28318530718f;
        }
        sPitch = sPitch < kMinPitch ? kMinPitch : (sPitch > kMaxPitch ? kMaxPitch : sPitch);
        return;
    }
    if (sChasing)
    {
        // Orbiting around the car: the same sign as a free look, so dragging right swings the view to the right.
        sOrbit -= dx * kMouseYaw;
        sOrbit = sOrbit > 2.8f ? 2.8f : (sOrbit < -2.8f ? -2.8f : sOrbit);
    }
    else
    {
        // A positive yaw turns the view to the left in this handedness (see BuildCamera), so dragging the mouse to
        // the right lowers it.
        sYaw -= dx * kMouseYaw;
    }
    sPitch -= dy * kMousePitch;
    sPitch = sPitch < kMinPitch ? kMinPitch : (sPitch > kMaxPitch ? kMaxPitch : sPitch);
    while (sYaw > 6.28318530718f)
    {
        sYaw -= 6.28318530718f;
    }
    while (sYaw < 0.0f)
    {
        sYaw += 6.28318530718f;
    }
}



// ---- the pedestrian: its size and its colours come from the sprite the game would have drawn --------------

// The pixels a sprite actually covers, which is what the parts of a body are measured against: the sprite box has a
// margin of transparent pixels, and its height is not the pedestrian's.
struct SpriteBox
{
    int mX0, mY0, mX1, mY1;
};


bool SpriteBounds(const STexture* pTexture, SpriteBox* pBox);

// How the colour of a part of the body is picked out of its band.
enum SampleMode
{
    kDominant,  // the most frequent colour: clothing
    kWarmest,   // the warmest colour: skin, never a jacket or a dark outline
    kDarkest,   // the darkest readable colour: hair
    kBrightest, // the brightest colour: chrome, lamps
    kReddest,   // the most saturated red: tail lamps
    kRubber     // the most frequent neutral dark grey: tyres (turn 329)
};

bool SampleSpriteColour(const STexture* pTexture, const SpriteBox& box, const float rect[4], SampleMode mode,
                        float out[3]);

// A pedestrian's part read out of its sprite as a colour *family*: the art shades one shirt with three or four reds,
// so the colour a body has to wear is the lightest of the family that covers most of the part, not the single most
// frequent pixel (which is usually the shadow side). `rect` is a rectangle of the sprite's opaque box.
bool SamplePedFamily(const STexture* pTexture, const SpriteBox& box, const float rect[4], bool skipSkin,
                     const float* pSkin, float out[3]);

// A sprite's pixels as RGBA, for the stand-in pass: the alpha is kept, because a sprite's background is the hole the
// quad has to leave.
struct PedLook
{
    float mScale;
    float mColours[8][3];  // shirt, pants, skin, hair, shoes, sleeve, vest, gear
    unsigned int mOutfit;  // PortModels3DDraw::PedOutfitBits: the garment layers the model wears
    bool mValid;
};

// Every body on screen keeps its own size and colours, so the cache is per type and palette rather than one slot.
// It is a map, not a fixed 32-slot table: the city's gang, service and civilian remaps plus the three bodies soon
// overflowed the table, and every variant past the limit then rescanned the sprite's pixels 7 times per frame and
// re-logged its look on every body of that kind on screen.
std::unordered_map<int, PedLook> sPedLooks;

// The colour of one sprite pixel, expanded through the palette the renderer would upload it with.
unsigned int SpritePixel(const STexture* pTexture, int x, int y)
{
    const int width = pTexture->field_E_width;
    const int height = pTexture->field_10_height;
    if (!pTexture->field_14_original_pixel_data_ptr || !pTexture->field_18_pPaltData || x < 0 || y < 0 || x >= width ||
        y >= height)
    {
        return 0;
    }
    const PalEntry* pPalette = reinterpret_cast<const PalEntry*>(pTexture->field_18_pPaltData);
    const u8 index = pTexture->field_14_original_pixel_data_ptr[static_cast<size_t>(y) * 256 + x];
    unsigned int colour = pPalette->mRgba[0][index];
    if ((colour >> 24) < 0x80)
    {
        return 0;  // transparent: the sprite's own silhouette
    }
    return colour | 0xFF000000u;
}

// ---- the sprite extractor: every sprite the game holds, packed into one atlas per type ----------------
//
// REG2_3D_DUMPATLAS=<folder> writes, once at start, one atlas per sprite type: a page with every sprite the game's
// cache can hand out, plus a JSON manifest of the rectangles. The pages are the same art the top-down view draws, so
// a model textured from them matches the sprite it stands in for.
struct SpriteRect
{
    char mName[64];
    int mX, mY, mW, mH;
};

// The remap variants of a sprite type live in the type's own set: cars in the car one, peds in the ped one.
const RemapTextureSet* RemapSetFor(int spriteType)
{
    switch (spriteType)
    {
        case 2:
            return &gTextureCache_15D8->mCarRemapTextures;
        case 3:
            return &gTextureCache_15D8->mPedRemapTextures;
        case 4:
        case 8:
            return &gTextureCache_15D8->mCodeObjRemapTextures;
        case 5:
            return &gTextureCache_15D8->mMapObjRemapTextures;
        case 6:
            return &gTextureCache_15D8->mUserRemapTextures;
        case 7:
            return &gTextureCache_15D8->mFontRemapTextures;
        default:
            return NULL;
    }
}

// Puts one sprite on the page, growing it as needed, unless the same texture with the same palette is already there:
// a remap swaps the palette under a texture, and both together are what a model wants to copy.
void PlaceSprite(std::vector<unsigned int>* pPage, int* pPageHeight, int* pPenX, int* pPenY, int* pRowHeight,
                 const STexture* pTexture, std::vector<SpriteRect>& rects,
                 std::vector<std::pair<const void*, const void*> >& seen, const char* pPrefix, int typeIndex,
                 int truePalette, int remap)
{
    for (size_t k = 0; k < seen.size(); k++)
    {
        if (seen[k].first == pTexture && seen[k].second == pTexture->field_18_pPaltData)
        {
            return;
        }
    }
    seen.emplace_back(pTexture, pTexture->field_18_pPaltData);
    const int kPageWidth = 1024;
    const int kPadding = 2;
    const int w = pTexture->field_E_width;
    const int h = pTexture->field_10_height;
    if (w <= 0 || h <= 0 || w > kPageWidth)
    {
        return;
    }
    if (*pPenX + w > kPageWidth)
    {
        *pPenX = 0;
        *pPenY += *pRowHeight + kPadding;
        *pRowHeight = 0;
    }
    const int needed = *pPenY + h;
    if (needed > *pPageHeight)
    {
        std::vector<unsigned int> bigger(static_cast<size_t>(kPageWidth) * static_cast<size_t>(needed), 0u);
        memcpy(&bigger[0], &(*pPage)[0], pPage->size() * sizeof(unsigned int));
        pPage->swap(bigger);
        *pPageHeight = needed;
    }
    for (int y = 0; y < h; y++)
    {
        for (int x = 0; x < w; x++)
        {
            (*pPage)[static_cast<size_t>(*pPenY + y) * kPageWidth + *pPenX + x] = SpritePixel(pTexture, x, y);
        }
    }
    SpriteRect rect;
    snprintf(rect.mName, sizeof(rect.mName), "%s_%03d_p%d_r%d", pPrefix, typeIndex, truePalette, remap);
    rect.mX = *pPenX;
    rect.mY = *pPenY;
    rect.mW = w;
    rect.mH = h;
    rects.push_back(rect);
    *pPenX += w + kPadding;
    *pRowHeight = h > *pRowHeight ? h : *pRowHeight;
}

// Puts a paletted sprite the dump built itself (a body with its door frames patched in) on the page: the same
// palette expansion SpritePixel does, so the tool reads the art exactly as the sprite cache would give it.
void PlacePaletted(std::vector<unsigned int>* pPage, int* pPageHeight, int* pPenX, int* pPenY, int* pRowHeight,
                   const unsigned char* pPixels, const STexture* pBase, int w, int h, std::vector<SpriteRect>& rects,
                   const char* pName)
{
    const int kPageWidth = 1024;
    const int kPadding = 2;
    if (w <= 0 || h <= 0 || w > kPageWidth)
    {
        return;
    }
    if (*pPenX + w > kPageWidth)
    {
        *pPenX = 0;
        *pPenY += *pRowHeight + kPadding;
        *pRowHeight = 0;
    }
    const int needed = *pPenY + h;
    if (needed > *pPageHeight)
    {
        std::vector<unsigned int> bigger(static_cast<size_t>(kPageWidth) * static_cast<size_t>(needed), 0u);
        memcpy(&bigger[0], &(*pPage)[0], pPage->size() * sizeof(unsigned int));
        pPage->swap(bigger);
        *pPageHeight = needed;
    }
    const PalEntry* pPalette = reinterpret_cast<const PalEntry*>(pBase->field_18_pPaltData);
    for (int y = 0; y < h; y++)
    {
        for (int x = 0; x < w; x++)
        {
            const u8 index = pPixels[static_cast<size_t>(y) * 256 + x];
            unsigned int colour = pPalette->mRgba[0][index];
            if ((colour >> 24) < 0x80)
            {
                colour = 0;
            }
            else
            {
                colour |= 0xFF000000u;
            }
            (*pPage)[static_cast<size_t>(*pPenY + y) * kPageWidth + *pPenX + x] = colour;
        }
    }
    SpriteRect rect;
    snprintf(rect.mName, sizeof(rect.mName), "%s", pName);
    rect.mX = *pPenX;
    rect.mY = *pPenY;
    rect.mW = w;
    rect.mH = h;
    rects.push_back(rect);
    *pPenX += w + kPadding;
    *pRowHeight = h > *pRowHeight ? h : *pRowHeight;
}

void DumpAtlases(const char* pFolder)
{
    if (!gTextureCache_15D8 || !pFolder || !pFolder[0])
    {
        return;
    }
    static const struct
    {
        int mType;
        const char* pName;
    } kTypes[] = {
        // sprite_types_enum: 1 object, 2 car, 3 ped, 4 code_obj1, 5 map_obj, 6 user, 7 font, 8 code_obj2.
        {1, "object"}, {2, "car"}, {3, "ped"}, {4, "code_obj1"},
        {5, "map_obj"}, {6, "user"}, {7, "font"}, {8, "code_obj2"},
    };
    const int kPageWidth = 1024;
    const int kPadding = 2;
    std::vector<unsigned int> page;
    std::vector<SpriteRect> rects;
    std::vector<std::pair<const void*, const void*> > seen;
    int written = 0;

    for (size_t t = 0; t < sizeof(kTypes) / sizeof(kTypes[0]); t++)
    {
        page.assign(static_cast<size_t>(kPageWidth) * 64, 0u);
        rects.clear();
        seen.clear();
        int pageHeight = 64;
        int penX = 0;
        int penY = 0;
        int rowHeight = 0;
        // Palette and remap both make variants: the remap is what gives a pedestrian his clothes and a car its
        // paint, so a model that wants the same look as the sprite has to know which one it is. The remaps live in
        // the type's own RemapTextureSet, indexed by the sprite's position within the type and by the variant.
        {
            const RemapTextureSet* pSet = RemapSetFor(kTypes[t].mType);
            // The type's own sprite count (a remap set is allocated with it); 512 was the old cap, which left the
            // code objects past it (traffic lights — 548+ — among them) out of the base-palette page.
            const int baseCount =
                (pSet && pSet->mRemapsPerSprite && pSet->mTextureCount) ? pSet->mTextureCount / pSet->mRemapsPerSprite : 512;
            for (int index = 0; index < (baseCount > 512 ? baseCount : 512); index++)
            {
                const STexture* pTexture = gTextureCache_15D8->GetSpriteTexture(
                    kTypes[t].mType, static_cast<u16>(index), palette_types_enum::sprites_2, 0);
                if (!pTexture || !pTexture->field_14_original_pixel_data_ptr || !pTexture->field_18_pPaltData)
                {
                    continue;
                }
                PlaceSprite(&page, &pageHeight, &penX, &penY, &rowHeight, pTexture,
                            rects, seen, kTypes[t].pName, index, 2, 0);
            }
            if (pSet && pSet->mpTextures && pSet->mRemapsPerSprite && pSet->mTextureCount)
            {
                const int spriteCount = pSet->mTextureCount / pSet->mRemapsPerSprite;
                for (int index = 0; index < spriteCount; index++)
                {
                    for (int remap = 0; remap < pSet->mRemapsPerSprite; remap++)
                    {
                        const STexture* pTexture = pSet->GetRemappedTexture(static_cast<s16>(index),
                                                                            static_cast<s16>(remap));
                        if (!pTexture || !pTexture->field_14_original_pixel_data_ptr || !pTexture->field_18_pPaltData)
                        {
                            continue;
                        }
                        // The true palette is what the game asked for when it built this variant: record it, so the
                        // tools can tell two remaps apart without comparing pixels.
                        const int truePalette = gGtx_0x106C
                                                    ? static_cast<int>(gGtx_0x106C->GetTruePalette(
                                                          pSet->mPalType, static_cast<s16>(remap)))
                                                    : -1;
                        PlaceSprite(&page, &pageHeight, &penX, &penY, &rowHeight, pTexture, rects, seen,
                                    kTypes[t].pName, index, truePalette, remap);
                    }
                }
            }
        }
        if (rects.empty())
        {
            continue;
        }
        char path[1024];
        snprintf(path, sizeof(path), "%s/atlas_%s.rgba", pFolder, kTypes[t].pName);
        if (FILE* pFile = fopen(path, "wb"))
        {
            // "RGBA" little endian, then the page size: the header the atlas tools read.
            const unsigned int header[3] = {0x41424752u, static_cast<unsigned int>(kPageWidth),
                                            static_cast<unsigned int>(pageHeight)};
            fwrite(header, sizeof(unsigned int), 3, pFile);
            fwrite(&page[0], sizeof(unsigned int), static_cast<size_t>(kPageWidth) * pageHeight, pFile);
            fclose(pFile);
        }
        snprintf(path, sizeof(path), "%s/atlas_%s.json", pFolder, kTypes[t].pName);
        if (FILE* pFile = fopen(path, "wb"))
        {
            fprintf(pFile, "{\"page\":\"atlas_%s.rgba\",\"width\":%d,\"height\":%d,\"sprites\":[\n",
                    kTypes[t].pName, kPageWidth, pageHeight);
            for (size_t r = 0; r < rects.size(); r++)
            {
                fprintf(pFile,
                        "  {\"name\":\"%s\",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}%s\n", rects[r].mName,
                        rects[r].mX, rects[r].mY, rects[r].mW, rects[r].mH, r + 1 == rects.size() ? "" : ",");
            }
            fprintf(pFile, "]}\n");
            fclose(pFile);
        }
        written++;
    }
    // Car damage: the game builds a mask per damage pattern and swaps the sprite for it, so these are textures of
    // their own rather than entries of the car page.
    {
        page.assign(static_cast<size_t>(kPageWidth) * 64, 0u);
        rects.clear();
        int pageHeight = 64;
        int penX = 0;
        int penY = 0;
        int rowHeight = 0;
        for (int index = 0; index < 512; index++)
        {
            const STexture* pTexture = gTextureCache_15D8->GetCarDamageTexture(static_cast<u16>(index));
            if (!pTexture || !pTexture->field_14_original_pixel_data_ptr || !pTexture->field_18_pPaltData)
            {
                continue;
            }
            const int w = pTexture->field_E_width;
            const int h = pTexture->field_10_height;
            if (w <= 0 || h <= 0 || w > kPageWidth)
            {
                continue;
            }
            if (penX + w > kPageWidth)
            {
                penX = 0;
                penY += rowHeight + kPadding;
                rowHeight = 0;
            }
            const int needed = penY + h;
            if (needed > pageHeight)
            {
                std::vector<unsigned int> bigger(static_cast<size_t>(kPageWidth) * static_cast<size_t>(needed), 0u);
                memcpy(&bigger[0], &page[0], page.size() * sizeof(unsigned int));
                page.swap(bigger);
                pageHeight = needed;
            }
            for (int y = 0; y < h; y++)
            {
                for (int x = 0; x < w; x++)
                {
                    page[static_cast<size_t>(penY + y) * kPageWidth + penX + x] = SpritePixel(pTexture, x, y);
                }
            }
            SpriteRect rect;
            snprintf(rect.mName, sizeof(rect.mName), "damage_%03d", index);
            rect.mX = penX;
            rect.mY = penY;
            rect.mW = w;
            rect.mH = h;
            rects.push_back(rect);
            penX += w + kPadding;
            rowHeight = h > rowHeight ? h : rowHeight;
        }
        if (!rects.empty())
        {
            char path[1024];
            snprintf(path, sizeof(path), "%s/atlas_damage.rgba", pFolder);
            if (FILE* pFile = fopen(path, "wb"))
            {
                const unsigned int header[3] = {0x41424752u, static_cast<unsigned int>(kPageWidth),
                                                static_cast<unsigned int>(pageHeight)};
                fwrite(header, sizeof(unsigned int), 3, pFile);
                fwrite(&page[0], sizeof(unsigned int), static_cast<size_t>(kPageWidth) * pageHeight, pFile);
                fclose(pFile);
            }
            snprintf(path, sizeof(path), "%s/atlas_damage.json", pFolder);
            if (FILE* pFile = fopen(path, "wb"))
            {
                fprintf(pFile, "{\"page\":\"atlas_damage.rgba\",\"width\":%d,\"height\":%d,\"sprites\":[\n",
                        kPageWidth, pageHeight);
                for (size_t r = 0; r < rects.size(); r++)
                {
                    fprintf(pFile,
                            "  {\"name\":\"%s\",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}%s\n", rects[r].mName,
                            rects[r].mX, rects[r].mY, rects[r].mW, rects[r].mH, r + 1 == rects.size() ? "" : ",");
                }
                fprintf(pFile, "]}\n");
                fclose(pFile);
            }
            written++;
        }
    }
    // Car doors: the game opens one as a delta patch over the body sprite — Car_Door::AnimateOpening sets a bit per
    // frame in the sprite's mask and DamageAreaFlags::ApplyDamageDeltas applies sprite_delta::ApplyToPixels (or
    // ApplyMirroredToPixels for the doors on the other side, which reuse the same art). That patched picture is the
    // only art that says where a door is, how long it is and where its hinge sits, so it is dumped as a run of its
    // own: open_<model>_d<door>_f<frame>, frame 1..4 = the game's own opening frames, frame 0 = the closed body that
    // atlas_car already carries.
    {
        page.assign(static_cast<size_t>(kPageWidth) * 64, 0u);
        rects.clear();
        int pageHeight = 64;
        int penX = 0;
        int penY = 0;
        int rowHeight = 0;
        static const int kFirstDelta[4] = {7, 24, 11, 28}; // Car_10.cpp: kDoorFirstDeltaIdx_61A808
        for (int model = 0; model < 256; model++)
        {
            const car_info* pInfo = gGtx_0x106C ? gGtx_0x106C->get_car_info_5AA3B0(static_cast<u8>(model)) : NULL;
            if (!pInfo)
            {
                continue;
            }
            const STexture* pBase = gTextureCache_15D8->GetSpriteTexture(sprite_types_enum::car_2, pInfo->sprite,
                                                                         palette_types_enum::sprites_2, 0);
            if (!pBase || !pBase->field_14_original_pixel_data_ptr || !pBase->field_18_pPaltData)
            {
                continue;
            }
            const int w = pBase->field_E_width;
            const int h = pBase->field_10_height;
            if (w <= 0 || h <= 0 || w > kPageWidth || h > 255)
            {
                continue;
            }
            const u16 trueIdx = gGtx_0x106C->GetSpriteTrueIndex(sprite_types_enum::car_2, pInfo->sprite);
            for (int door = 0; door < pInfo->num_doors && door < 4; door++)
            {
                for (int frame = 1; frame <= 4; frame++)
                {
                    const u8 deltaIdx = static_cast<u8>(kFirstDelta[door] + frame - 1);
                    const bool mirrored = deltaIdx >= 22;
                    sprite_delta* pDelta =
                        gGtx_0x106C->get_delta(trueIdx, static_cast<u8>(mirrored ? deltaIdx - 17 : deltaIdx));
                    if (!pDelta)
                    {
                        continue;
                    }
                    std::vector<unsigned char> pixels(static_cast<size_t>(256) * static_cast<size_t>(h), 0);
                    for (int y = 0; y < h; y++)
                    {
                        memcpy(&pixels[static_cast<size_t>(y) * 256],
                               pBase->field_14_original_pixel_data_ptr + static_cast<size_t>(y) * 256, 256);
                    }
                    if (mirrored)
                    {
                        pDelta->ApplyMirroredToPixels(&pixels[0], static_cast<u32>(w));
                    }
                    else
                    {
                        pDelta->ApplyToPixels(&pixels[0]);
                    }
                    char name[64];
                    snprintf(name, sizeof(name), "open_%03d_d%d_f%d", model, door, frame);
                    PlacePaletted(&page, &pageHeight, &penX, &penY, &rowHeight, &pixels[0], pBase, w, h, rects, name);
                }
            }
        }
        if (!rects.empty())
        {
            char path[1024];
            snprintf(path, sizeof(path), "%s/atlas_car_open.rgba", pFolder);
            if (FILE* pFile = fopen(path, "wb"))
            {
                const unsigned int header[3] = {0x41424752u, static_cast<unsigned int>(kPageWidth),
                                                static_cast<unsigned int>(pageHeight)};
                fwrite(header, sizeof(unsigned int), 3, pFile);
                fwrite(&page[0], sizeof(unsigned int), static_cast<size_t>(kPageWidth) * pageHeight, pFile);
                fclose(pFile);
            }
            snprintf(path, sizeof(path), "%s/atlas_car_open.json", pFolder);
            if (FILE* pFile = fopen(path, "wb"))
            {
                fprintf(pFile, "{\"page\":\"atlas_car_open.rgba\",\"width\":%d,\"height\":%d,\"sprites\":[\n",
                        kPageWidth, pageHeight);
                for (size_t r = 0; r < rects.size(); r++)
                {
                    fprintf(pFile,
                            "  {\"name\":\"%s\",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}%s\n", rects[r].mName,
                            rects[r].mX, rects[r].mY, rects[r].mW, rects[r].mH,
                            r + 1 == rects.size() ? "" : ",");
                }
                fprintf(pFile, "]}\n");
                fclose(pFile);
            }
            written++;
            LogLine("[render3d] car door frames: %d entries (atlas_car_open)\n", (int)rects.size());
        }
    }
    LogLine("[render3d] atlases: %d pages written to %s\n", written, pFolder);
}

// ---- the game's own damaged / door-open sprite art for the top-down card (turn 633) ---------------------------
// In the classic 2D frame Sprite::Draw chooses a car's texture through the game's damage mask: GetOrBuildDamageMask
// copies the sprite and applies the delta bits of mDamagedAreas — the damage deltas and the door-opening animation
// frames (Car_Door::Service sets the door bits there) — and the mask cache's STexture is the picture the quad draws;
// at dusk/night the light deltas are drawn as a second, unlit colour-keyed quad. The top-down 3D view intercepts
// Sprite::Draw (HideSprite) and its card sampled the base sprite texture only, so a car never showed damage or
// opened its doors. The mask cache reuses its 48 slots for other cars, so its STexture cannot be the cache key of
// its own: these derived keys hold a snapshot of the patched pixels under their content (sprite index, delta bits,
// palette, lights layer). CarCardTextures below runs the original Sprite::Draw selection.
struct DerivedSprite
{
    u16 mSpriteIdx;
    u16 mPalette;
    const void* mPalettePtr;
    u32 mDeltas;
    bool mLights;
    int mWidth;
    int mHeight;
    std::vector<unsigned int> mPixels;
};
std::deque<DerivedSprite> sDerivedSprites;

const DerivedSprite* FindDerivedSprite(const void* pKey)
{
    for (size_t i = 0; i < sDerivedSprites.size(); i++)
    {
        if (&sDerivedSprites[i] == pKey)
        {
            return &sDerivedSprites[i];
        }
    }
    return nullptr;
}

const void* DerivedSpriteKey(const STexture* pTexture, u16 spriteIdx, u32 deltas, u16 palette, bool lights)
{
    if (!pTexture || !pTexture->field_14_original_pixel_data_ptr || !pTexture->field_18_pPaltData)
    {
        return nullptr;
    }
    const int width = pTexture->field_E_width;
    const int height = pTexture->field_10_height;
    if (width <= 0 || height <= 0)
    {
        return nullptr;
    }
    for (size_t i = 0; i < sDerivedSprites.size(); i++)
    {
        const DerivedSprite& d = sDerivedSprites[i];
        if (d.mSpriteIdx == spriteIdx && d.mPalette == palette && d.mPalettePtr == pTexture->field_18_pPaltData &&
            d.mDeltas == deltas && d.mLights == lights && d.mWidth == width && d.mHeight == height)
        {
            return &d;
        }
    }
    DerivedSprite d;
    d.mSpriteIdx = spriteIdx;
    d.mPalette = palette;
    d.mPalettePtr = pTexture->field_18_pPaltData;
    d.mDeltas = deltas;
    d.mLights = lights;
    d.mWidth = width;
    d.mHeight = height;
    d.mPixels.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
    for (int y = 0; y < height; y++)
    {
        for (int x = 0; x < width; x++)
        {
            d.mPixels[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] =
                SpritePixel(pTexture, x, y);
        }
    }
    sDerivedSprites.push_back(d);
    return &sDerivedSprites.back();
}

// A car's sprite card textures, chosen exactly as Sprite::Draw does (the original damage / door-delta logic):
// *ppBody is the key of the patched sprite (the base texture when the car has no deltas) and *ppLights the key of
// the lights-only overlay drawn unlit over the car at dusk/night, or null. Returns true when *ppBody changed.
bool CarCardTextures(Sprite* pSprite, const STexture* pBase, const void** ppBody, const void** ppLights)
{
    *ppBody = pBase;
    *ppLights = nullptr;
    Car* pCar = pSprite ? pSprite->AsCar() : nullptr;
    if (!pCar || !pBase || !gGtx_0x106C || !gTextureCache_15D8)
    {
        return false;
    }
    u16 spriteIdx = gGtx_0x106C->GetSpriteTrueIndex(pSprite->mSpriteTypeEnum, pSprite->mTypeSpriteIdx);
    const sprite_index* pSpriteIndex = gGtx_0x106C->get_sprite_index(spriteIdx);
    if (!pSpriteIndex)
    {
        return false;
    }
    const u16 palette = static_cast<u16>(pSprite->GetTruePalette());
    const u32 carFlags = pCar->mDamagedAreas.GetRaw();
    const bool lit = PortDayNight::Lit();
    if (lit)
    {
        if (pCar->HasBottomLeftRoofLight())
        {
            pCar->mDamagedAreas.SetGlobal0();
        }
        else if (pCar->IsFbiCar())
        {
            pCar->mDamagedAreas.SetGlobal1();
        }
        else
        {
            pCar->mDamagedAreas.SetGlobal2();
        }
        pCar->mDamagedAreas.ClearGlobalFlags();
    }
    const u32 bodyDeltas = pCar->mDamagedAreas.m_var;
    u8 bRet = 0;
    const s16 bodyMask = pCar->mDamagedAreas.GetOrBuildDamageMask(spriteIdx, bRet, palette, false);
    if (bodyMask >= 0)
    {
        if (bRet)
        {
            gTextureCache_15D8->SetCarDamageTextureSizeAndPalette(static_cast<u16>(bodyMask), pSpriteIndex->mWidth,
                                                                 pSpriteIndex->mHeight, palette);
        }
        const STexture* pDamage = gTextureCache_15D8->GetCarDamageTexture(static_cast<u16>(bodyMask));
        const void* pKey = DerivedSpriteKey(pDamage, spriteIdx, bodyDeltas, palette, false);
        if (pKey)
        {
            *ppBody = pKey;
        }
    }
    pCar->mDamagedAreas.m_var = carFlags;
    if (lit)
    {
        pCar->mDamagedAreas.MaskWithGlobalFlags();
        const u32 lightDeltas = pCar->mDamagedAreas.m_var;
        if (lightDeltas)
        {
            u8 bRetLights = 0;
            const s16 lightMask = pCar->mDamagedAreas.GetOrBuildDamageMask(spriteIdx, bRetLights, palette, true);
            if (lightMask >= 0)
            {
                if (bRetLights)
                {
                    gTextureCache_15D8->SetCarDamageTextureSizeAndPalette(static_cast<u16>(lightMask),
                                                                         pSpriteIndex->mWidth,
                                                                         pSpriteIndex->mHeight, palette);
                }
                const STexture* pLights = gTextureCache_15D8->GetCarDamageTexture(static_cast<u16>(lightMask));
                const void* pKey = DerivedSpriteKey(pLights, spriteIdx, lightDeltas, palette, true);
                if (pKey)
                {
                    *ppLights = pKey;
                }
            }
        }
        pCar->mDamagedAreas.m_var = carFlags;
    }
    return *ppBody != pBase || *ppLights != nullptr;
}

bool LoadSpritePixels(const void* pKey, PortModels3DDraw::SpriteSource* pOut)
{
    if (const DerivedSprite* pDerived = FindDerivedSprite(pKey))
    {
        pOut->mPixels = &pDerived->mPixels[0];
        pOut->mWidth = pDerived->mWidth;
        pOut->mHeight = pDerived->mHeight;
        return true;
    }
    const STexture* pTexture = static_cast<const STexture*>(pKey);
    if (!pTexture || !pTexture->field_14_original_pixel_data_ptr || !pTexture->field_18_pPaltData)
    {
        return false;
    }
    const int width = pTexture->field_E_width;
    const int height = pTexture->field_10_height;
    if (width <= 0 || height <= 0 || width > 256 || height > 256)
    {
        return false;
    }
    static std::vector<unsigned int> sPixels;
    sPixels.assign(static_cast<size_t>(width) * static_cast<size_t>(height), 0);
    for (int y = 0; y < height; y++)
    {
        for (int x = 0; x < width; x++)
        {
            sPixels[static_cast<size_t>(y) * static_cast<size_t>(width) + x] = SpritePixel(pTexture, x, y);
        }
    }
    pOut->mPixels = &sPixels[0];
    pOut->mWidth = width;
    pOut->mHeight = height;
    return true;
}

bool SpriteBounds(const STexture* pTexture, SpriteBox* pBox)
{
    pBox->mX0 = pTexture->field_E_width;
    pBox->mY0 = pTexture->field_10_height;
    pBox->mX1 = -1;
    pBox->mY1 = -1;
    for (int y = 0; y < pTexture->field_10_height; y++)
    {
        for (int x = 0; x < pTexture->field_E_width; x++)
        {
            if (!SpritePixel(pTexture, x, y))
            {
                continue;
            }
            if (x < pBox->mX0)
            {
                pBox->mX0 = x;
            }
            if (y < pBox->mY0)
            {
                pBox->mY0 = y;
            }
            if (x > pBox->mX1)
            {
                pBox->mX1 = x;
            }
            if (y > pBox->mY1)
            {
                pBox->mY1 = y;
            }
        }
    }
    return pBox->mX1 >= pBox->mX0 && pBox->mY1 >= pBox->mY0;
}

float Luminance(unsigned int colour)
{
    return 0.299f * ((colour & 0xFF) / 255.0f) + 0.587f * (((colour >> 8) & 0xFF) / 255.0f) +
           0.114f * (((colour >> 16) & 0xFF) / 255.0f);
}

bool SampleSpriteColour(const STexture* pTexture, const SpriteBox& box, const float rect[4], SampleMode mode,
                        float out[3])
{
    const float width = static_cast<float>(box.mX1 - box.mX0);
    const float height = static_cast<float>(box.mY1 - box.mY0);
    const int x0 = box.mX0 + static_cast<int>(rect[0] * width);
    const int x1 = box.mX0 + static_cast<int>(rect[2] * width + 0.5f);
    const int y0 = box.mY0 + static_cast<int>(rect[1] * height);
    const int y1 = box.mY0 + static_cast<int>(rect[3] * height + 0.5f);
    unsigned int counts[64];
    unsigned int colours[64];
    int n = 0;
    for (int y = y0; y <= y1; y++)
    {
        for (int x = x0; x <= x1; x++)
        {
            const unsigned int colour = SpritePixel(pTexture, x, y);
            if (!colour)
            {
                continue;
            }
            int slot = -1;
            for (int i = 0; i < n; i++)
            {
                if (colours[i] == colour)
                {
                    slot = i;
                    break;
                }
            }
            if (slot < 0 && n < 64)
            {
                slot = n++;
                colours[slot] = colour;
                counts[slot] = 0;
            }
            if (slot >= 0)
            {
                counts[slot]++;
            }
        }
    }
    if (n == 0)
    {
        return false;
    }
    // A pedestrian is a dozen pixels tall, so a band holds a handful of palette entries rather than a gradient and
    // the most frequent one is the part's colour; the two other modes exist because the sprite's own outlines, its
    // hair and its skin share a band.
    int best = 0;
    float bestScore = -1e9f;
    for (int i = 0; i < n; i++)
    {
        const float lum = Luminance(colours[i]);
        const float r = (colours[i] & 0xFF) / 255.0f;
        const float b = ((colours[i] >> 16) & 0xFF) / 255.0f;
        float score = static_cast<float>(counts[i]);
        switch (mode)
        {
        case kWarmest:
            // Skin is the warm, bright part of the band: a dark jacket and a teal shirt both score below it.
            score = (r - b) * 2.0f + lum * 0.5f + static_cast<float>(counts[i]) * 0.05f;
            break;
        case kDarkest:
            // Hair is the darkest colour that is still a colour, not the near black of the outline.
            score = lum >= 0.04f ? -lum : -1e6f;
            break;
        case kBrightest:
            score = lum + static_cast<float>(counts[i]) * 0.02f;
            break;
        case kReddest:
            // A tail lamp is the reddest pixel of the rear band: the brighter reds beat the grey bumper and the
            // dark outline even when they are only a handful of pixels.
            score = (r - b) * 2.0f + (r - ((colours[i] >> 8) & 0xFF) / 255.0f) * 1.0f + lum * 0.15f;
            break;
        case kRubber:
        {
            // The tyre the art draws: its wheel blobs are a neutral dark grey (luminance about 0.17, rgb about
            // 46, 40, 44), lighter than the near-black outline (kDarkest, about 0.06) the model used to paint the
            // whole tyre with (turn 329). A neutral colour nearest that luminance and frequent wins — the most
            // frequent neutral grey of a car sprite is its windscreen blue-grey (0.27), which read as pale rubber.
            const float g = static_cast<float>((colours[i] >> 8) & 0xFF) / 255.0f;
            const float hi = r > g ? (r > b ? r : b) : (g > b ? g : b);
            const float lo = r < g ? (r < b ? r : b) : (g < b ? g : b);
            const float sat = hi > 0.02f ? (hi - lo) / hi : 0.0f;
            const float off = lum > 0.17f ? lum - 0.17f : 0.17f - lum;
            score = (sat < 0.30f && lum >= 0.10f && lum <= 0.30f)
                        ? static_cast<float>(counts[i]) / (1.0f + off * 50.0f)
                        : (lum >= 0.04f ? -lum : -1e6f);
            break;
        }
        case kDominant:
        default:
            // The outline is a dark rim around everything and never decides a material while anything readable is in
            // the band.
            score = lum >= 0.16f ? static_cast<float>(counts[i]) : -static_cast<float>(counts[i]) * 0.1f;
            break;
        }
        if (score > bestScore)
        {
            bestScore = score;
            best = i;
        }
    }
    if (bestScore < -1e5f)
    {
        return false; // nothing in the band met the mode's test (kRubber on a sprite with no grey dark)
    }
    // The palette words go to GL as they are: little endian bytes are R, G, B, A, so the word's low byte is red.
    const unsigned int colour = colours[best];
    out[0] = (colour & 0xFF) / 255.0f;
    out[1] = ((colour >> 8) & 0xFF) / 255.0f;
    out[2] = ((colour >> 16) & 0xFF) / 255.0f;
    return true;
}

// Skin, in the sense a pedestrian's sprite uses: a tan — red above green above blue, with the green close enough to
// the red that it is not a shirt, the blue close enough to the green that it is not a yellow hat, and bright enough
// that it is not hair. The old test ("the warmest colour of the face band") picked the green hands of half the
// pedestrians, because on those the face is hidden and green beats tan on the score.
bool IsSkinColour(unsigned int colour)
{
    const float r = (colour & 0xFF) / 255.0f;
    const float g = ((colour >> 8) & 0xFF) / 255.0f;
    const float b = ((colour >> 16) & 0xFF) / 255.0f;
    return r > g && g > b && g >= r * 0.40f && g <= r * 0.88f && b >= g * 0.30f && b <= g * 0.85f && r >= 0.35f;
}

// The chroma of a colour, squeezed to a coarse bucket: two shades of the same shirt land in the same or a
// neighbouring bucket, a shirt and the skin beside it never do.
int ChromaBucket(unsigned int colour)
{
    const int r = static_cast<int>(colour & 0xFF);
    const int g = static_cast<int>((colour >> 8) & 0xFF);
    const int b = static_cast<int>((colour >> 16) & 0xFF);
    const int high = r > g ? (r > b ? r : b) : (g > b ? g : b);
    if (high <= 0)
    {
        return 0;
    }
    const int qr = (r * 4 + high / 2) / high;
    const int qg = (g * 4 + high / 2) / high;
    const int qb = (b * 4 + high / 2) / high;
    return qr * 25 + qg * 5 + qb;
}

// Whether a colour is the skin tone measured on the face: the shading of one skin keeps its channel ratios (green
// to red, blue to green) and only the luminance moves. The generic tan test also let peach, orange and beige
// shirts through, and those were then excluded from the cloth sample; comparing against the face's own ratios
// keeps the shirt while still catching the darker and lighter shades of the same skin.
bool MatchesSkin(unsigned int colour, const float skin[3])
{
    const float r = (colour & 0xFF) / 255.0f;
    const float g = ((colour >> 8) & 0xFF) / 255.0f;
    const float b = ((colour >> 16) & 0xFF) / 255.0f;
    if (r < 0.05f || g < 0.04f || b < 0.02f)
    {
        return false;
    }
    const float sr = skin[0] > 0.05f ? skin[0] : 0.65f;
    const float sg = skin[1] > 0.04f ? skin[1] : 0.44f;
    const float sb = skin[2] > 0.02f ? skin[2] : 0.31f;
    const float lum = 0.299f * r + 0.587f * g + 0.114f * b;
    const float skinLum = 0.299f * sr + 0.587f * sg + 0.114f * sb;
    if (lum < skinLum * 0.38f || lum > skinLum * 2.4f)
    {
        return false;
    }
    return fabsf(g / r - sg / sr) <= 0.12f && fabsf(b / g - sb / sg) <= 0.12f;
}

// Two coarse chroma buckets are the same family when they differ by at most one step on each axis: palette shading
// can land on either side of the quantisation boundary, and exact-bucket matching split a shirt's main colour in
// two and let a smaller detail win.
bool SameChromaFamily(int a, int b)
{
    const int dr = a / 25 - b / 25;
    if (dr < -1 || dr > 1)
    {
        return false;
    }
    const int dg = (a / 5) % 5 - (b / 5) % 5;
    if (dg < -1 || dg > 1)
    {
        return false;
    }
    const int db = a % 5 - b % 5;
    return db >= -1 && db <= 1;
}

bool SamplePedFamily(const STexture* pTexture, const SpriteBox& box, const float rect[4], bool skipSkin,
                     const float* pSkin, float out[3])
{
    const float width = static_cast<float>(box.mX1 - box.mX0);
    const float height = static_cast<float>(box.mY1 - box.mY0);
    const int x0 = box.mX0 + static_cast<int>(rect[0] * width);
    const int x1 = box.mX0 + static_cast<int>(rect[2] * width + 0.5f);
    const int y0 = box.mY0 + static_cast<int>(rect[1] * height);
    const int y1 = box.mY0 + static_cast<int>(rect[3] * height + 0.5f);
    // A pedestrian's sprite is a handful of pixels: 96 distinct colours is far more than any of them has, and the
    // pass gives up on the (hypothetical) sprite that has more.
    unsigned int colours[96];
    int counts[96];
    int buckets[96];
    int n = 0;
    for (int y = y0; y <= y1; y++)
    {
        for (int x = x0; x <= x1; x++)
        {
            const unsigned int colour = SpritePixel(pTexture, x, y);
            if (!colour || (skipSkin && (pSkin ? MatchesSkin(colour, pSkin) : IsSkinColour(colour))))
            {
                continue;
            }
            int slot = -1;
            for (int i = 0; i < n; i++)
            {
                if (colours[i] == colour)
                {
                    slot = i;
                    break;
                }
            }
            if (slot < 0)
            {
                if (n >= static_cast<int>(sizeof(colours) / sizeof(colours[0])))
                {
                    continue;
                }
                slot = n++;
                colours[slot] = colour;
                counts[slot] = 0;
                buckets[slot] = ChromaBucket(colour);
            }
            counts[slot]++;
        }
    }
    if (n == 0)
    {
        return false;
    }
    // The family that covers the most of the band: every colour of it is the same part of the body.
    int bestBucket = buckets[0];
    int bestCount = -1;
    for (int i = 0; i < n; i++)
    {
        int family = 0;
        for (int j = 0; j < n; j++)
        {
            if (SameChromaFamily(buckets[j], buckets[i]))
            {
                family += counts[j];
            }
        }
        if (family > bestCount)
        {
            bestCount = family;
            bestBucket = buckets[i];
        }
    }
    // The lightest shade of that family that is still used more than in passing: the art's own lit side, which is
    // the colour the 3D body wears while its shading draws the darker sides.
    const int floor = bestCount >= 16 ? bestCount / 8 : 2;
    unsigned int pick = 0;
    float pickLum = -1.0f;
    for (int pass = 0; pass < 2 && pick == 0; pass++)
    {
        for (int i = 0; i < n; i++)
        {
            if (!SameChromaFamily(buckets[i], bestBucket))
            {
                continue;
            }
            if (pass == 0 && counts[i] < floor)
            {
                continue;
            }
            const float lum = Luminance(colours[i]);
            if (lum > pickLum)
            {
                pickLum = lum;
                pick = colours[i];
            }
        }
    }
    if (pick == 0)
    {
        return false;
    }
    out[0] = (pick & 0xFF) / 255.0f;
    out[1] = ((pick >> 8) & 0xFF) / 255.0f;
    out[2] = ((pick >> 16) & 0xFF) / 255.0f;
    return true;
}

// A vehicle's colours, all read from the car sprite the game would have drawn — the sprite the game recoloured with
// this car's own remap, so a red car stays red and two cars of the same model can differ. Slots 0..3 are the paint
// of the body, the dark parts, the bright ones and the tail lamps; turn 329 added 4 (the tyre rubber) and 5 (a
// neutral steel rim derived from the bright part); turn 384 added 6 (the headlamp lens) and 7 (the bumper bars);
// turn 385 added 8 (the windows: the sprite's glass class colour, so a canopy remapped violet is violet instead of
// the trim's near-black). Every slot but the rim is sampled by the pixel analyzer's material model from the pixels
// of that part's own material (CarPartSamples). Turn 345 makes slot 4 rubber-black: the art's wheel grey is sampled
// for its tint only and scaled down to a near-black luminance (kRubberBlack).
void ReadCarLook(const STexture* pTexture, float colours[9][3])
{
    for (int i = 0; i < 9; i++)
    {
        colours[i][0] = colours[i][1] = colours[i][2] = 0.7f;
    }
    colours[3][0] = 0.75f;
    colours[3][1] = 0.10f;
    colours[3][2] = 0.08f;
    colours[4][0] = 0.050f;
    colours[4][1] = 0.050f;
    colours[4][2] = 0.053f;
    colours[5][0] = 0.70f;
    colours[5][1] = 0.72f;
    colours[5][2] = 0.76f;
    colours[6][0] = 0.82f;
    colours[6][1] = 0.80f;
    colours[6][2] = 0.72f;
    colours[7][0] = 0.30f;
    colours[7][1] = 0.30f;
    colours[7][2] = 0.32f;
    colours[8][0] = 0.045f;
    colours[8][1] = 0.058f;
    colours[8][2] = 0.075f;
    SpriteBox box;
    if (!pTexture || !SpriteBounds(pTexture, &box))
    {
        return;
    }
    static const float kBody[4] = {0.20f, 0.28f, 0.80f, 0.72f};
    static const float kAll[4] = {0.05f, 0.05f, 0.95f, 0.95f};
    // The art's first rows are the car's rear (the quad's uv 0 is the rear-left corner): the rear band of the sprite
    // is the top of the image, not the bottom (turn 384 — it sat at 0.70..0.98, the front).
    static const float kRear[4] = {0.08f, 0.02f, 0.92f, 0.30f};
    // Turn 384: the pixel analyzer's material model samples every part's colour from the pixels it recognised as that
    // part's own material — the paint from the paint class (weighted median), the chrome from the chrome class, the
    // lamps from the lens class at each end, the trim and the bumper bars from the neutral trim. Where the sprite has
    // no pixel of a material the old global samples stand in: the darkest readable colour, the brightest, the
    // reddest of the rear band, the neutral wheel grey.
    float parts[9][3];
    bool have[9] = {};
    const bool analysed = PortModels3DDraw::CarPartSamples(pTexture, parts, have);
    if (analysed && have[0])
    {
        for (int c = 0; c < 3; c++)
        {
            colours[0][c] = parts[0][c];
        }
    }
    else if (!PortModels3DDraw::CarPaintSample(pTexture, colours[0]))
    {
        SampleSpriteColour(pTexture, box, kBody, kDominant, colours[0]);
    }
    if (analysed && have[1])
    {
        for (int c = 0; c < 3; c++)
        {
            colours[1][c] = parts[1][c];
        }
    }
    else
    {
        SampleSpriteColour(pTexture, box, kAll, kDarkest, colours[1]);
    }
    if (analysed && have[2])
    {
        for (int c = 0; c < 3; c++)
        {
            colours[2][c] = parts[2][c];
        }
    }
    else
    {
        SampleSpriteColour(pTexture, box, kAll, kBrightest, colours[2]);
    }
    if (analysed && have[3])
    {
        for (int c = 0; c < 3; c++)
        {
            colours[3][c] = parts[3][c];
        }
    }
    else
    {
        SampleSpriteColour(pTexture, box, kRear, kReddest, colours[3]);
    }
    // The rubber: the sprite's neutral dark grey (the wheel blobs). The brightest colour is usually the paint's own
    // highlight (a warm cream on a copper car), so the rim is a steel made from it: mostly its luminance.
    if (analysed && have[4])
    {
        for (int c = 0; c < 3; c++)
        {
            colours[4][c] = parts[4][c];
        }
    }
    else if (!SampleSpriteColour(pTexture, box, kAll, kRubber, colours[4]))
    {
        for (int c = 0; c < 3; c++)
        {
            colours[4][c] = colours[1][c];
        }
    }
    // Turn 345: the tyre is rubber-black. The art's wheel grey (~0.17 luminance) is a top-down convention for a
    // 1-px tyre; lit by the street in 3D it read as dusty concrete, and on a brown van as brown. The sampled colour
    // survives only as a faint tint at a fixed near-black luminance: `kRubberBlack` is the target and the sample's
    // own ratio to its luminance (≈ 1 for a neutral grey) nudges each channel a little.
    static const float kRubberBlack = 0.050f;
    {
        const float rubberLum = 0.299f * colours[4][0] + 0.587f * colours[4][1] + 0.114f * colours[4][2];
        for (int c = 0; c < 3; c++)
        {
            const float tint = rubberLum > 1e-4f ? colours[4][c] / rubberLum : 1.0f;
            colours[4][c] = kRubberBlack * (0.30f + 0.70f * tint);
            colours[4][c] = colours[4][c] > 1.0f ? 1.0f : colours[4][c];
        }
    }
    const float bright = 0.299f * colours[2][0] + 0.587f * colours[2][1] + 0.114f * colours[2][2];
    for (int c = 0; c < 3; c++)
    {
        const float steel = bright * 1.08f;
        const float value = colours[2][c] * 0.25f + steel * 0.75f;
        colours[5][c] = value > 1.0f ? 1.0f : value;
    }
    // Turn 384: the headlamp lenses and the bumper bars have their own slots — the lens colour the art's lamps are
    // drawn in (white, amber, or the cop cars' blue), and the trim/chrome the art draws on the bumpers. The chrome
    // colour and the trim colour stand in when the sprite has no pixel of that material.
    if (analysed && have[6])
    {
        for (int c = 0; c < 3; c++)
        {
            colours[6][c] = parts[6][c];
        }
    }
    else
    {
        for (int c = 0; c < 3; c++)
        {
            colours[6][c] = colours[2][c];
        }
    }
    if (analysed && have[7])
    {
        for (int c = 0; c < 3; c++)
        {
            colours[7][c] = parts[7][c];
        }
    }
    else
    {
        for (int c = 0; c < 3; c++)
        {
            colours[7][c] = colours[1][c];
        }
    }
    // Turn 385: the windows wear the sprite's own glass colour (the glass class the material model found: the art
    // draws the canopy in the remap's colour, a violet one on a gold car). A sprite with no glass pixel at all keeps
    // the smoked tint the glass faces always had before.
    if (analysed && have[8])
    {
        for (int c = 0; c < 3; c++)
        {
            colours[8][c] = parts[8][c];
        }
    }
}

// The dock crane: Source/Cranes.cpp InitCrane builds one out of sprite objects — a tower base, a rotor, four jib
// segments with their hoist ropes, the counterweight, the trolley and the hook. Its art is a picture of a crane drawn
// by the game's own top-down view as those sprites lie: Crane::InitCrane creates every part at the same ground z and
// Crane::UpdateCraneSprites only places each one along the jib and turns it by the crane angle. The 3D view keeps the
// game's art laid flat (standing it up as billboards was a row of lattice fences; a model of it was a machine the game
// never had), with one block of clearance under the arm so a car does not drive through it: the arm rides one cell up
// (kCraneArmLift) and the tower is carried that extra cell — the base art is laid at the arm's height as well, or the
// jib would hang in the air with nothing under it.
const float kCraneArmLift = 1.0f;

// How far above its object's own z a crane part is drawn, or -1 when the object is not part of a crane. The tower base
// is the one part the game creates off the ground (two cells under the quay, Crane::InitCrane), so it is laid back on
// the quay; the arm and everything that rides it are created on the ground and lifted one cell from there.
float CranePartLift(int objectIdx)
{
    switch (objectIdx)
    {
    case objects::crane_base_137:
        return 2.0f;
    case objects::crane_rotor_135:
    case objects::crane_cables_134:
    case objects::crane_counterweight_140:
    case objects::crane_arm_252:
    case 260:
    case 261:
    case 262:
    case 263:
    case objects::crane_hook_136:
        return kCraneArmLift;
    default:
        return -1.0f;
    }
}

// The crane's art, drawn from the crane pool every frame. The sprite hook only sees a part while the game's own
// renderer is drawing it, and it draws the sprites inside about ten cells of the player, one part at a time: the arm
// appeared a segment at a time and in full only from right next to it. Walking the pool gives every part every frame,
// wherever the camera stands. The parts keep the game's own xy, z and crane angle (Crane::UpdateCraneSprites writes
// them), lifted by CranePartLift, drawn flat (the art is the crane seen from above) and they cast their silhouette
// into the sun's map like the rest of the street.
void AddCraneArt()
{
    // Turn 540: the top-down 3D view is the game's 2D picture, so the crane comes from the game's own sprite draws
    // (HideSprite's billboard branch) instead of this 3D-view stand-in — the flat parts duplicated the game's cards
    // and the mast was a visible 3D model in a view that shows sprites only.
    if (sTopDown3D || !gCranePool_D9C || !gTextureCache_15D8)
    {
        return;
    }
    for (s32 i = 0; i < gCranePool_D9C->mCount && i < 10; i++)
    {
        Crane& crane = gCranePool_D9C->mCranes[i];
        Object* parts[13] = {crane.mCraneBaseObj, crane.mRotorObj,    crane.mPartObj0, crane.mPartObj1,
                             crane.mPartObj2,    crane.mPartObj3,     crane.mPartObj4, crane.mPartObj5,
                             crane.mPartObj6,    crane.mPartObj7,     crane.mPartObj8, crane.mCounterweightObj,
                             crane.mHookObj};
        for (int k = 0; k < 13; k++)
        {
            Object* pPart = parts[k];
            if (!pPart || !pPart->mSprite || !pPart->mDefinition)
            {
                continue;
            }
            Sprite* pS = pPart->mSprite;
            const int objectIdx = pPart->mDefinition->mObjectIdx;
            const float lift = CranePartLift(objectIdx);
            if (lift < 0.0f)
            {
                continue;
            }
            if (!pS->mpVisualShape)
            {
                // Crane::InitCrane creates the parts through the object pool and a sprite is only measured when the
                // game draws it, which it may not have done yet.
                pS->EnsureVisualShape();
                if (!pS->mpVisualShape)
                {
                    continue;
                }
            }
            // The mast the raised arm stands on is a model one block tall (tools/models/blender/build_crane_mast.py):
            // the art's own tower, brought back once the flat post read as a stray billboard at the jib. The rest of
            // the crane stays the game's sprite art, laid flat.
            const int mast =
                objectIdx == objects::crane_base_137 ? PortModels3D::FindObject(objects::crane_base_137) : -1;
            const STexture* pTex = gTextureCache_15D8->GetSpriteTexture(pS->mSpriteTypeEnum, pS->mTypeSpriteIdx,
                                                                        pS->mPaletteType, pS->mRemap);
            if (mast < 0 && !pTex)
            {
                continue;
            }
            const float x = ToF(pS->mXy.x), y = ToF(pS->mXy.y), z = SpriteZ(pS);
            const float w = ToF(pS->mpVisualShape->mWidth), h = ToF(pS->mpVisualShape->mHeight);
            const float angle = ToF(pS->mRotation.rValue) * kAng16ToRadians;
            if (mast >= 0)
            {
                PortModels3DDraw::Add(mast, x, y, z + lift, 1.0f, angle, true);
            }
            else
            {
                PortModels3DDraw::AddFlatSprite(pTex, x, y, z + lift, w, h, angle, true);
            }
            sInstances++;
        }
    }
}

// The gang phones: every state of the four colours is the same phone booth object — not ringing, ringing, answered,
// after answer and the dead one. The model stands in for all of them; the frame colour and the handset colour are
// read from the sprite the game picked for this state and remap.
bool IsPhoneObject(int objectIdx)
{
    switch (objectIdx)
    {
    case objects::blue_phone_not_ringing_163:
    case objects::blue_phone_164:
    case objects::dead_phone_174:
    case objects::red_phone_not_ringing_176:
    case objects::red_phone_177:
    case objects::yellow_phone_not_ringing_178:
    case objects::yellow_phone_179:
    case objects::green_phone_not_ringing_180:
    case objects::green_phone_181:
    case objects::blue_phone_after_answer_184:
    case objects::blue_phone_answered_185:
    case objects::red_phone_after_answer_186:
    case objects::red_phone_answered_187:
    case objects::yellow_phone_after_answer_188:
    case objects::yellow_phone_answered_189:
    case objects::green_phone_after_answer_190:
    case objects::green_phone_answered_191:
        return true;
    default:
        return false;
    }
}

// The phone booth's four colours: the gang colour (the dominant colour of the sprite's opaque box: the frame is
// most of the art), the dark parts, the bright ones and the handset (beige in the idle frame, orange in the ringing
// ones, which is how the game's own sprite draws it).
void ReadPhoneLook(const STexture* pTexture, float colours[4][3])
{
    for (int i = 0; i < 4; i++)
    {
        colours[i][0] = colours[i][1] = colours[i][2] = 0.7f;
    }
    colours[0][0] = 0.16f;
    colours[0][1] = 0.42f;
    colours[0][2] = 0.78f;
    colours[3][0] = 0.86f;
    colours[3][1] = 0.24f;
    colours[3][2] = 0.08f;
    SpriteBox box;
    if (!pTexture || !SpriteBounds(pTexture, &box))
    {
        return;
    }
    static const float kAll[4] = {0.05f, 0.05f, 0.95f, 0.95f};
    // The phone sprite (code_obj1 510..512, 32 x 30 px, opaque box 25 x 29) puts the handset on the right-hand
    // wall: its grip runs down the column 21 px into the box, rows 11..17 of the box. The reddest pixel of the whole
    // box took the saturated gang frame on the red and yellow remaps (255,0,0 / 255,232,0) and painted the handset
    // the same colour as the wall; the grip band holds receiver pixels only, so every gang keeps the art's beige
    // idle handset and its orange ringing one (frames 511/512).
    static const float kHandsetGrip[4] = {0.88f, 0.40f, 0.89f, 0.60f};
    SampleSpriteColour(pTexture, box, kAll, kDominant, colours[0]);
    SampleSpriteColour(pTexture, box, kAll, kDarkest, colours[1]);
    SampleSpriteColour(pTexture, box, kAll, kBrightest, colours[2]);
    SampleSpriteColour(pTexture, box, kHandsetGrip, kReddest, colours[3]);
    // The sprite paints the booth in a flat bright gang colour: a whole wall of it in 3D is a glowing slab. Keep the
    // hue that identifies the phone's gang, pull the value down to painted metal and let the shader's grain and
    // streaks (uGrime) break the surface up.
    for (int c = 0; c < 3; c++)
    {
        const float luma = 0.30f * colours[0][0] + 0.59f * colours[0][1] + 0.11f * colours[0][2];
        colours[0][c] = (colours[0][c] * 0.56f + luma * 0.10f);
    }
}

// The traffic light's lit lens: the game swaps the lighting object's sprite between three variants (Source/
// TrafficLights.cpp sprite offsets 0/1/2 = red, green, amber; 18 x 4 px lamp bars). The bright colour of the bar is
// what the lens glows with, and the offset names which of the head's three lenses it is — the models' lens pitch is
// 6 px of that bar, 0.09375 cells (tools/blender/build_traffic_light.py).
const float kTrafficLensPitch = 0.09375f;

void ReadTrafficLampLook(const STexture* pTexture, float colour[3])
{
    colour[0] = 1.0f;
    colour[1] = 0.45f;
    colour[2] = 0.14f;
    SpriteBox box;
    if (!pTexture || !SpriteBounds(pTexture, &box))
    {
        return;
    }
    // The lamp bar's art is a gradient from a pale core to a saturated rim; the lamp's own colour is the most
    // saturated pixel, not the pale core a dominant-colour sample would pick.
    unsigned int best = 0;
    float bestScore = -1.0f;
    for (int y = box.mY0; y <= box.mY1; y++)
    {
        for (int x = box.mX0; x <= box.mX1; x++)
        {
            const unsigned int c = SpritePixel(pTexture, x, y);
            if (!c)
            {
                continue;
            }
            const float r = (c & 0xFF) / 255.0f;
            const float g = ((c >> 8) & 0xFF) / 255.0f;
            const float b = ((c >> 16) & 0xFF) / 255.0f;
            const float hi = r > g ? (r > b ? r : b) : (g > b ? g : b);
            const float lo = r < g ? (r < b ? r : b) : (g < b ? g : b);
            const float score = (hi - lo) + 0.15f * Luminance(c);
            if (score > bestScore)
            {
                bestScore = score;
                best = c;
            }
        }
    }
    if (best)
    {
        colour[0] = (best & 0xFF) / 255.0f;
        colour[1] = ((best >> 8) & 0xFF) / 255.0f;
        colour[2] = ((best >> 16) & 0xFF) / 255.0f;
    }
}

// Which static level prop an object definition is drawn as: not a modelled prop, a plain model (the shrubs, the
// traffic light housing, the crusher, the roadblock, the bollard), the gang phone booth, or the traffic light's
// lit lens.
enum StaticPropKind
{
    kPropNone = 0,
    kPropModel = 1,
    kPropPhone = 2,
    kPropTrafficLamp = 3,
};

// A static map object's 3D model, from its definition index. A bush the player can be pushed through (`bush_11`) and
// the one that moves when something hits it (`moving_bush_123`) become the two shrub shapes; every phone state (all
// four gang colours, ringing or not, answered or dead) is the one phone booth model, `obj_0.glb`. A traffic light is
// two objects: the post and housing (`traffic_light_hull_170` -> obj_170.glb) and the lit lens hanging 0.094 cells
// toward the road (`traffic_light_lighting_255` -> obj_255.glb), whose sprite names the lens colour and which of the
// head's three lenses is lit. -1 when the object is not one of the modelled props.
int StaticPropModel(int objectIdx, int* pKind)
{
    const bool phone = IsPhoneObject(objectIdx);
    int model = -1;
    int kind = kPropNone;
    if (objectIdx == objects::bush_11)
    {
        model = PortModels3D::FindBush(0);
        kind = kPropModel;
    }
    else if (objectIdx == objects::moving_bush_123)
    {
        model = PortModels3D::FindBush(1);
        kind = kPropModel;
    }
    else if (phone)
    {
        model = PortModels3D::FindObject(0);
        kind = kPropPhone;
    }
    else if (objectIdx == objects::traffic_light_hull_170)
    {
        model = PortModels3D::FindObject(170);
        kind = kPropModel;
    }
    else if (objectIdx == objects::traffic_light_lighting_255)
    {
        model = PortModels3D::FindObject(255);
        kind = kPropTrafficLamp;
    }
    else if (objectIdx == objects::crusher_piston_142)
    {
        model = PortModels3D::FindObject(142);
        kind = kPropModel;
    }
    else if (objectIdx == objects::crusher_piston_base_150)
    {
        model = PortModels3D::FindObject(150);
        kind = kPropModel;
    }
    else if (objectIdx == objects::roadblock_21)
    {
        model = PortModels3D::FindObject(21);
        kind = kPropModel;
    }
    else if (objectIdx == objects::bollard_2)
    {
        model = PortModels3D::FindObject(2);
        kind = kPropModel;
    }
    if (pKind)
    {
        *pKind = kind;
    }
    return model;
}

// Places one modelled static prop from the live game object: the same model, variant, colours and glow the sprite
// hook used to place, for every prop in the object pool.
void AddStaticPropModel(const Sprite* p, const Object* pObject, const STexture* pSpriteTexture, int objectIdx,
                        int model, int kind)
{
    // The view change's dissolve: at the top-down end of the swoop the prop is still its game sprite (drawn as a
    // billboard from HideSprite), and the model fades in over it as the camera dives.
    const float modelBlend = ViewTransitionModelBlend();
    if (modelBlend <= 0.001f)
    {
        return;
    }
    static const bool sVegDbg = getenv("REG2_3D_OBJDBG") != NULL;
    if (sVegDbg)
    {
        static int sVegLogged;
        if (sVegLogged < 8)
        {
            sVegLogged++;
            fprintf(stderr, "[objdbg] object %d drawn as %s model %d at %.1f %.1f\n", objectIdx,
                    kind == kPropPhone         ? "phone"
                    : objectIdx == objects::traffic_light_hull_170   ? "traffic hull"
                    : kind == kPropTrafficLamp   ? "traffic lamp"
                    : objectIdx == objects::crusher_piston_142      ? "crusher piston"
                    : objectIdx == objects::crusher_piston_base_150 ? "crusher base"
                    : objectIdx == objects::roadblock_21            ? "roadblock"
                    : objectIdx == objects::bollard_2               ? "bollard"
                                                                    : "bush",
                    model, ToF(p->mXy.x), ToF(p->mXy.y));
        }
    }
    const float angle = ToF(p->mRotation.rValue) * kAng16ToRadians;
    if (kind == kPropTrafficLamp)
    {
        float colours[4][3];
        float lamp[3];
        ReadTrafficLampLook(pSpriteTexture, lamp);
        for (int i = 0; i < 4; i++)
        {
            colours[i][0] = lamp[0];
            colours[i][1] = lamp[1];
            colours[i][2] = lamp[2];
        }
        // The sprite offset is the lens: 0 red, 1 green, 2 amber (TrafficLights.cpp). In the head's own frame the
        // lenses run red-amber-green along local x; the game's rotation turns local x into the world as (cos, -sin).
        const int offset = static_cast<int>(p->mTypeSpriteIdx - pObject->mDefinition->mBaseSpriteIdx);
        const float lensX = offset == 0 ? -kTrafficLensPitch : (offset == 1 ? kTrafficLensPitch : 0.0f);
        const float day = sSunDayWeight < 0.0f ? 0.0f : (sSunDayWeight > 1.0f ? 1.0f : sSunDayWeight);
        // Always lit as the sprite is, and a full lamp after dark.
        const float glow = 0.45f + 0.55f * (1.0f - day);
        PortModels3DDraw::AddObject(model, ToF(p->mXy.x) + lensX * cosf(angle),
                                    ToF(p->mXy.y) - lensX * sinf(angle), SpriteZ(p), 1.0f, angle, colours, glow);
    }
    else if (kind == kPropPhone)
    {
        float colours[4][3];
        ReadPhoneLook(pSpriteTexture, colours);
        // The phone rings in the game's own ringing definitions (the four clones of blue_phone_164, one per gang):
        // only the handset lights up then, gently pulsing on the frame clock. Every other phone state and every other
        // part of the booth stays unlit.
        const bool ringing = objectIdx == objects::blue_phone_164 || objectIdx == objects::red_phone_177 ||
                             objectIdx == objects::yellow_phone_179 || objectIdx == objects::green_phone_181;
        const float glow = ringing ? 0.72f + 0.28f * sinf(static_cast<float>(sFramesDrawn) * 0.30f) : 0.0f;
        static const bool sPhoneDbg = getenv("REG2_3D_PHONEDBG") != NULL;
        if (sPhoneDbg)
        {
            static unsigned int sPhoneSeen[16];
            static int sPhoneSeenCount;
            const unsigned int key = (static_cast<unsigned int>(objectIdx) << 24) |
                                     (static_cast<unsigned int>(p->mTypeSpriteIdx) << 8) |
                                     (static_cast<unsigned int>(p->mPaletteType) << 4) |
                                     static_cast<unsigned int>(p->mRemap);
            bool seen = false;
            for (int i = 0; i < sPhoneSeenCount; i++)
            {
                if (sPhoneSeen[i] == key)
                {
                    seen = true;
                    break;
                }
            }
            if (!seen && sPhoneSeenCount < 16)
            {
                sPhoneSeen[sPhoneSeenCount++] = key;
                fprintf(stderr,
                        "[phonedbg] object %d at %.2f,%.2f sprite %d palette %d remap %d: frame %.2f %.2f %.2f, "
                        "handset %.2f %.2f %.2f, ringing %d glow %.2f\n",
                        objectIdx, ToF(p->mXy.x), ToF(p->mXy.y), (int)p->mTypeSpriteIdx, (int)p->mPaletteType,
                        (int)p->mRemap, colours[0][0], colours[0][1], colours[0][2], colours[3][0], colours[3][1],
                        colours[3][2], ringing ? 1 : 0, glow);
            }
        }
        PortModels3DDraw::AddObject(model, ToF(p->mXy.x), ToF(p->mXy.y), SpriteZ(p), 1.0f, angle, colours, glow);
    }
    else
    {
        PortModels3DDraw::Add(model, ToF(p->mXy.x), ToF(p->mXy.y), SpriteZ(p), 1.0f, angle);
    }
    if (modelBlend < 0.999f)
    {
        PortModels3DDraw::SetLastFade(modelBlend);
    }
    sInstances++;
}

// The level's static props every frame, straight from the game's object pool: the sprite hook only sees the sprites
// the game's own sprite grid draws, inside its view box (~10-60 cells, shrinking as the camera zooms in), so a phone
// booth, a traffic light, a shrub, a bollard or the crusher popped in and out down the street while the trees and the
// crane stood to the horizon. The pool holds every static prop of the level for as long as it exists (a destroyed one
// is gone, a hit shrub becomes the moving bush, the phone state is its live definition), and the model pass culls it
// by the view's own frustum and far plane. Cars and pedestrians are not taken from here: their range stays what the
// game keeps in memory.
void AddStaticObjectModels()
{
    if (PortModels3DDraw::SpritesInsteadOfModels() || !gObject_2C_Pool)
    {
        return;
    }
    const int poolCount = static_cast<int>(sizeof(gObject_2C_Pool->mPool) / sizeof(gObject_2C_Pool->mPool[0]));
    static const bool sStaticDbg = getenv("REG2_3D_STATICDBG") != nullptr;
    int added = 0;
    int kindCounts[4] = {0};
    for (int i = 0; i < poolCount; i++)
    {
        const Object& object = gObject_2C_Pool->mPool[i];
        if (object.mId == 0 || !object.mSprite || !object.mDefinition)
        {
            continue;
        }
        const int objectIdx = object.mDefinition->mObjectIdx;
        int kind = kPropNone;
        const int model = StaticPropModel(objectIdx, &kind);
        if (model < 0)
        {
            continue;
        }
        const Sprite* p = object.mSprite;
        const STexture* pSpriteTexture = nullptr;
        if ((kind == kPropPhone || kind == kPropTrafficLamp) && gTextureCache_15D8)
        {
            pSpriteTexture = gTextureCache_15D8->GetSpriteTexture(p->mSpriteTypeEnum, p->mTypeSpriteIdx,
                                                                 p->mPaletteType, p->mRemap);
        }
        AddStaticPropModel(p, &object, pSpriteTexture, objectIdx, model, kind);
        added++;
        if (kind >= 0 && kind < 4)
        {
            kindCounts[kind]++;
        }
    }
    if (sStaticDbg && (sFramesDrawn % 120) == 0)
    {
        fprintf(stderr, "[static] %d pool props added (plain %d, phone %d, traffic lamp %d) of %d pool entries", added,
                kindCounts[kPropModel], kindCounts[kPropPhone], kindCounts[kPropTrafficLamp], poolCount);
        if (gViewCamera)
        {
            fprintf(stderr, ", game view x %.1f..%.1f y %.1f..%.1f", gViewCamera->mViewBounds.mLeft.ToFloat(),
                    gViewCamera->mViewBounds.mRight.ToFloat(), gViewCamera->mViewBounds.mTop.ToFloat(),
                    gViewCamera->mViewBounds.mBottom.ToFloat());
        }
        fprintf(stderr, "\n");
    }
}

// The share of a band's opaque pixels that is skin. The arm band of a pedestrian whose look is a T-shirt with bare
// arms (the player's own) is all skin; the cloth sampler, which skips skin, has then nothing left to read there but
// the edge of the shirt and painted his sleeves in the shirt's colour.
float BandSkinShare(const STexture* pTexture, const SpriteBox& box, const float rect[4], const float* pSkin)
{
    const float width = static_cast<float>(box.mX1 - box.mX0);
    const float height = static_cast<float>(box.mY1 - box.mY0);
    const int x0 = box.mX0 + static_cast<int>(rect[0] * width);
    const int x1 = box.mX0 + static_cast<int>(rect[2] * width + 0.5f);
    const int y0 = box.mY0 + static_cast<int>(rect[1] * height);
    const int y1 = box.mY0 + static_cast<int>(rect[3] * height + 0.5f);
    int skin = 0;
    int total = 0;
    for (int y = y0; y <= y1; y++)
    {
        for (int x = x0; x <= x1; x++)
        {
            const unsigned int colour = SpritePixel(pTexture, x, y);
            if (!colour)
            {
                continue;
            }
            total++;
            if (pSkin ? MatchesSkin(colour, pSkin) : IsSkinColour(colour))
            {
                skin++;
            }
        }
    }
    return total > 0 ? static_cast<float>(skin) / static_cast<float>(total) : 0.0f;
}

// A pedestrian's six material colours (shirt, pants, skin, hair, shoes, sleeve), read out of the art of the sprite
// it is drawn with, plus the two the model derives from them (vest, gear: belt, pouches, holster, gloves). The ped's
// clothes are its palette, but the frames are the same body turned and animated, so the caller has to hand this the
// base frame of the variant (see ReadPedLook): a band of rows is the head on one frame and the legs on the next.
// `pBareArms` is set when the arms are skin (the look is a T-shirt, no sleeves to draw).
int SamplePedColours(const STexture* pTexture, float out[8][3], bool* pBareArms = nullptr)
{
    // The parts, as rectangles of that frame's opaque box (the head above, the torso, the arms at the sides, the legs
    // and the shoes below). Each is read as a colour family — the lit shade of the family that covers most of the
    // band — and a band whose families are all skin (a hand hanging in it) is skipped rather than read as cloth.
    static const float kParts[5][4] = {
        {0.15f, 0.28f, 0.85f, 0.66f},  // shirt, the torso
        {0.05f, 0.68f, 0.95f, 0.86f},  // pants, the legs
        {0.25f, 0.00f, 0.75f, 0.16f},  // hair, only the top of the head (a wider band reads the shirt collar)
        {0.15f, 0.86f, 0.95f, 1.00f},  // shoes, the feet
        {0.00f, 0.30f, 0.25f, 0.80f},  // sleeve, the arm down one side
    };
    SpriteBox box;
    const bool haveBox = SpriteBounds(pTexture, &box);
    int found = 0;
    if (haveBox)
    {
        // Skin first, from the face band (the head between the hair's top and the torso). The old whole-figure tan
        // scan also caught peach and orange shirts, dropped them from the cloth sample and made the arms look bare;
        // a frame whose face is hidden falls back to the whole figure's tan family. The measured tone is then what
        // the cloth bands and the arm band exclude / count as skin (MatchesSkin), not the generic tan test.
        unsigned int colours[96];
        int counts[96];
        int n = 0;
        const auto collectSkin = [&](const float rect[4]) {
            const float width = static_cast<float>(box.mX1 - box.mX0);
            const float height = static_cast<float>(box.mY1 - box.mY0);
            const int rx0 = box.mX0 + static_cast<int>(rect[0] * width);
            const int rx1 = box.mX0 + static_cast<int>(rect[2] * width + 0.5f);
            const int ry0 = box.mY0 + static_cast<int>(rect[1] * height);
            const int ry1 = box.mY0 + static_cast<int>(rect[3] * height + 0.5f);
            for (int y = ry0; y <= ry1; y++)
            {
                for (int x = rx0; x <= rx1; x++)
                {
                    const unsigned int colour = SpritePixel(pTexture, x, y);
                    if (!colour || !IsSkinColour(colour))
                    {
                        continue;
                    }
                    int slot = -1;
                    for (int i = 0; i < n; i++)
                    {
                        if (colours[i] == colour)
                        {
                            slot = i;
                            break;
                        }
                    }
                    if (slot < 0)
                    {
                        if (n >= static_cast<int>(sizeof(colours) / sizeof(colours[0])))
                        {
                            continue;
                        }
                        slot = n++;
                        colours[slot] = colour;
                        counts[slot] = 0;
                    }
                    counts[slot]++;
                }
            }
        };
        static const float kFaceBand[4] = {0.30f, 0.14f, 0.70f, 0.30f};
        static const float kWholeBox[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        collectSkin(kFaceBand);
        if (n == 0)
        {
            collectSkin(kWholeBox);
        }
        int skinCount = 0;
        unsigned int skinColour = 0;
        for (int i = 0; i < n; i++)
        {
            skinCount += counts[i];
        }
        for (int i = 0; i < n && skinCount >= 2; i++)
        {
            if (counts[i] * 8 >= skinCount && Luminance(colours[i]) > Luminance(skinColour))
            {
                skinColour = colours[i];
            }
        }
        bool haveSkin = false;
        if (skinColour)
        {
            out[2][0] = (skinColour & 0xFF) / 255.0f;
            out[2][1] = ((skinColour >> 8) & 0xFF) / 255.0f;
            out[2][2] = ((skinColour >> 16) & 0xFF) / 255.0f;
            found++;
            haveSkin = true;
        }
        else
        {
            // No tan family anywhere in the art: a grey sprite (a monochrome or desaturated figure), and the neutral
            // grey fallback then gave the model a grey face. The skin belongs to the body, not to the clothes the
            // palette happens to paint, so a sprite with no skin tone in it gets a plain mid tan.
            out[2][0] = 0.65f;
            out[2][1] = 0.44f;
            out[2][2] = 0.31f;
        }
        // The five cloth parts: shirt, pants, hair, shoes, sleeve (the material slots in PedLook's order).
        static const int kSlots[5] = {0, 1, 3, 4, 5};
        bool have[5];
        for (int i = 0; i < 5; i++)
        {
            have[i] = SamplePedFamily(pTexture, box, kParts[i], true, haveSkin ? out[2] : nullptr, out[kSlots[i]]);
            if (have[i])
            {
                found++;
            }
        }
        // A part with nothing of its own in its band takes a neighbour's colour instead of the neutral grey: a
        // pedestrian in one-piece overalls has no trousers to tell from its shirt, and one whose feet are hidden
        // wears its trousers' colour on its shoes.
        if (!have[1])
        {
            memcpy(out[1], out[0], sizeof(out[1]));
        }
        if (!have[3])
        {
            memcpy(out[4], out[1], sizeof(out[4]));
        }
        if (!have[4])
        {
            memcpy(out[5], out[0], sizeof(out[5]));
        }
        if (!have[2])
        {
            memcpy(out[3], out[4], sizeof(out[3]));
        }
        // Bare arms: the arm band is all skin, so the sleeve is the skin too — the model then wears the arm itself
        // (ped_skin_arm) with no sleeve over it, and the outfit says so (kPedBareArms).
        if (BandSkinShare(pTexture, box, kParts[4], haveSkin ? out[2] : nullptr) >= 0.5f)
        {
            memcpy(out[5], out[2], sizeof(out[5]));
            if (pBareArms)
            {
                *pBareArms = true;
            }
        }
    }
    // The two colours the sprite's six slots do not carry: the vest is the shirt in dark leather, the gear (belt,
    // pouches, holster, gloves) the shoes' dark. A look with a palette of its own (the player's render) overrides
    // them in ReadPedLook.
    for (int c = 0; c < 3; c++)
    {
        out[6][c] = out[0][c] * 0.45f;
        out[7][c] = out[4][c];
    }
    return found;
}

// How tall a pedestrian of this sprite type stands, in cells, from the game's own sprite index table: the height
// the type's frames take most often. The drawn shape height of a ped frame is a per-frame number in that table
// (type 3: 0.16 for a body lying on the ground, 0.25 standing, 0.34 mid-jump and in the aim pose), so a model
// scaled from the frame the game happened to be drawing when the body first appeared stood a third taller or
// shorter than the next one — the player was seen growing or shrinking between runs because his first frame
// differed. The colours were already read from frame 0 for the same reason; the size now has its own reference.
float PedReferenceHeight(int spriteType)
{
    if (!gGtx_0x106C)
    {
        return 0.0f;
    }
    int counts[128] = {0};
    int best = 0;
    int bestCount = 0;
    for (int idx = 0; idx < 64; idx++)
    {
        const u16 trueIdx = gGtx_0x106C->GetSpriteTrueIndex(spriteType, static_cast<s16>(idx));
        const sprite_index* pIndex = gGtx_0x106C->get_sprite_index(trueIdx);
        if (!pIndex || pIndex->mHeight == 0 || pIndex->mHeight >= 128)
        {
            continue;
        }
        const int count = ++counts[pIndex->mHeight];
        if (count > bestCount || (count == bestCount && pIndex->mHeight > best))
        {
            best = pIndex->mHeight;
            bestCount = count;
        }
    }
    return best > 0 ? best / 64.0f : 0.0f;
}

// How long the body of this sprite type is, in cells, from the same frame table: the lying frames draw the body on
// the ground at its full length (about 48 px wide in the 64 px cell), while the standing art is foreshortened by the
// top-down view to some 16x18 px. That length is the person's height, and it is what a standing 3D body is scaled
// to: the projected standing art is 0.25 cells vertically, but the body itself is roughly three times that.
float PedBodyLength(int spriteType)
{
    if (!gGtx_0x106C)
    {
        return 0.0f;
    }
    int best = 0;
    for (int idx = 0; idx < 64; idx++)
    {
        const u16 trueIdx = gGtx_0x106C->GetSpriteTrueIndex(spriteType, static_cast<s16>(idx));
        const sprite_index* pIndex = gGtx_0x106C->get_sprite_index(trueIdx);
        if (!pIndex)
        {
            continue;
        }
        int dim = pIndex->mWidth > pIndex->mHeight ? pIndex->mWidth : pIndex->mHeight;
        if (dim > 0 && dim < 128 && dim > best)
        {
            best = dim;
        }
    }
    return best > 0 ? best / 64.0f : 0.0f;
}

// The rig is authored 0.422 tall; the sprite the game draws is a known number of cells, and the model is scaled so
// the two agree, which is what keeps the proportions against the map.
// The sprite block a pedestrian's body is drawn from: the sprite index is the body's base plus the pose's offset,
// the three bodies being 158 sprites apart (`Char::UpdateAnimState`: civilian_0 = 0, character_1 = 158, cop_2 =
// 316). A look (remap) is only meaningful on the body it was painted for — the cop block's remap 0 is the blue
// police uniform and the civilian block's remap 0 a red shirt — so the colours have to be read from the block the
// body is drawn with, not from sprite 0 of the type (which is the civilian block: every cop came out in the
// civilians' clothes).
int PedSpriteBlockBase(int spriteIdx)
{
    if (spriteIdx >= 316)
    {
        return 316;
    }
    if (spriteIdx >= 158)
    {
        return 158;
    }
    return 0;
}

void ReadPedLook(Sprite* pSprite, PedLook* pLook)
{
    // The sprite index (mTypeSpriteIdx) changes with every animation frame, so it is deliberately not part of the key:
    // the size and the colours are read once per pedestrian type, and the model keeps them. The body's block is part
    // of the key: the three blocks have palettes of their own.
    const int blockBase = PedSpriteBlockBase(static_cast<int>(pSprite->mTypeSpriteIdx));
    const int key = (static_cast<int>(pSprite->mSpriteTypeEnum) << 20) ^ (blockBase << 10) ^
                    (static_cast<int>(pSprite->mPaletteType) << 6) ^ ((static_cast<int>(pSprite->mRemap) + 1) & 0x3F);
    if (getenv("REG2_3D_PEDSCALEDBG"))
    {
        // The frame the body happened to be on, against the reference the scale is taken from, plus every frame's own
        // drawn height of the type so the spread can be checked: the numbers PedReferenceHeight picks the mode of.
        static bool sDumped;
        const int type = static_cast<int>(pSprite->mSpriteTypeEnum);
        if (!sDumped)
        {
            sDumped = true;
            // Every type around a pedestrian, so a run that only ever sees the player still shows the whole spread.
            LogLine("[pedscale] reference heights by sprite type:");
            for (int t = 0; t < 12; t++)
            {
                LogLine(" %d:%.2f", t, PedReferenceHeight(t));
            }
            LogLine("\n[pedscale] type %d: reference %.3f cells, frames", type, PedReferenceHeight(type));
            for (int idx = 0; idx < 40; idx++)
            {
                const u16 trueIdx = gGtx_0x106C->GetSpriteTrueIndex(type, static_cast<s16>(idx));
                const sprite_index* pIndex = gGtx_0x106C->get_sprite_index(trueIdx);
                LogLine(" %d:%.2f", idx, pIndex ? pIndex->mHeight / 64.0f : 0.0f);
            }
            LogLine("\n");
        }
    }
    {
        std::unordered_map<int, PedLook>::const_iterator it = sPedLooks.find(key);
        if (it != sPedLooks.end() && it->second.mValid)
        {
            *pLook = it->second;
            return;
        }
    }
    pLook->mValid = false;
    pLook->mOutfit = 0u;
    // The fallback is a pedestrian-sized body, not a doubled one: a missing visual shape must not make the character
    // tower over the street.
    pLook->mScale = 0.6f;
    for (int i = 0; i < 8; i++)
    {
        pLook->mColours[i][0] = 0.72f;
        pLook->mColours[i][1] = 0.72f;
        pLook->mColours[i][2] = 0.75f;
    }
    if (!gTextureCache_15D8)
    {
        return;
    }
    const STexture* pTexture = gTextureCache_15D8->GetSpriteTexture(pSprite->mSpriteTypeEnum, pSprite->mTypeSpriteIdx,
                                                                   pSprite->mPaletteType, pSprite->mRemap);
    if (!pTexture)
    {
        return;
    }
    // Size: the body's own length from the frame table (the lying frames draw it flat on the ground, un-foreshortened:
    // see PedBodyLength). The rig is authored 0.422 tall, so the scale makes the 3D body that many cells tall.
    {
        float cells = PedBodyLength(static_cast<int>(pSprite->mSpriteTypeEnum));
        if (cells <= 0.05f && pSprite->mpVisualShape)
        {
            const float w = ToF(pSprite->mpVisualShape->mWidth);
            const float h = ToF(pSprite->mpVisualShape->mHeight);
            cells = w > h ? w : h;
        }
        if (cells > 0.05f)
        {
            pLook->mScale = cells / 0.422f;
            // The guard: a body stands between 0.35 and 0.55 of a cell in the street (the lying sprite is about
            // 0.44 cells long: 28 px in the 64 px cell). Anything outside means a wrong reference or a model authored
            // at another scale.
            const float world = 0.422f * pLook->mScale;
            if (world < 0.35f || world > 0.55f)
            {
                static bool sWarned;
                if (!sWarned)
                {
                    sWarned = true;
                    LogLine("[render3d] ped scale off: type %d reference %.3f cells -> %.3f of a cell tall (expected "
                            "0.35..0.55)\n",
                            static_cast<int>(pSprite->mSpriteTypeEnum), cells, world);
                }
            }
        }
    }
    if (getenv("REG2_3D_PEDDBG"))
    {
        // The sprite itself, as a PPM: where the head, the torso and the legs sit in it decides which part of the
        // sprite each material is coloured from.
        char ppmName[64];
        snprintf(ppmName, sizeof(ppmName), "ped_sprite_%dx%d_t%d_%d.ppm", pTexture->field_E_width,
                 pTexture->field_10_height, static_cast<int>(pSprite->mSpriteTypeEnum),
                 static_cast<int>(pSprite->mTypeSpriteIdx));
        if (FILE* pPpm = fopen(ppmName, "wb"))
        {
            const int w = pTexture->field_E_width;
            const int h = pTexture->field_10_height;
            fprintf(pPpm, "P6\n%d %d\n255\n", w, h);
            for (int y = 0; y < h; y++)
            {
                for (int x = 0; x < w; x++)
                {
                    const unsigned int c = SpritePixel(pTexture, x, y);
                    const unsigned char rgb[3] = {static_cast<unsigned char>(c & 0xFF),
                                                  static_cast<unsigned char>((c >> 8) & 0xFF),
                                                  static_cast<unsigned char>((c >> 16) & 0xFF)};
                    fwrite(rgb, 1, 3, pPpm);
                }
            }
            fclose(pPpm);
        }
        const PalEntry* pPal = reinterpret_cast<const PalEntry*>(pTexture->field_18_pPaltData);
        const u8 centre = pTexture->field_14_original_pixel_data_ptr[(pTexture->field_10_height / 2) * 256 +
                                                                    pTexture->field_E_width / 2];
        fprintf(stderr, "[peddbg] idx %d raw %04x rgba0 %08x rgba1 %08x pal0 %08x/%08x pal1 %08x/%08x\n", centre,
                pPal->mRaw[centre], pPal->mRgba[0][centre], pPal->mRgba[1][centre], pPal->mRgba[0][0], pPal->mRaw[0],
                pPal->mRgba[0][1], pPal->mRaw[1]);
    }
    // Colours: the sprite art is drawn turned with the character (eight directions, eight frames each), so a band of
    // rows is the head on one frame and the legs on the next — the old sampler read the green hands as skin on a
    // third of the pedestrians and the outline as hair on another third. Frame 0 **of the body's own block** with
    // the same palette and remap is always the same body seen from the same side, and the clothes live in the
    // palette, so the colours are read there once and worn for good; the size still comes from the frame the game is
    // drawing.
    const PortPedLooks::Look look = PortPedLooks::Of(blockBase, static_cast<int>(pSprite->mRemap));
    pLook->mOutfit = look.mOutfit;
    const STexture* pLookTexture = pTexture;
    if (const STexture* pBase = gTextureCache_15D8->GetSpriteTexture(pSprite->mSpriteTypeEnum,
                                                                   static_cast<u16>(blockBase), pSprite->mPaletteType,
                                                                   pSprite->mRemap))
    {
        pLookTexture = pBase;
    }
    bool bareArms = false;
    const int found = SamplePedColours(pLookTexture, pLook->mColours, &bareArms);
    if (found <= 0)
    {
        SamplePedColours(pTexture, pLook->mColours, &bareArms);
    }
    if (bareArms)
    {
        pLook->mOutfit |= PortModels3DDraw::kPedBareArms;
    }
    if (look.mOwnColours)
    {
        // The look's own palette (the player: the official render) rather than the sprite's six colours, which paint
        // him in a black T-shirt and carry no vest, gloves or belt at all.
        memcpy(pLook->mColours, PortPedLooks::kPlayerColours, sizeof(pLook->mColours));
        pLook->mOutfit |= PortModels3DDraw::kPedAuthoredColours;
    }

    pLook->mValid = found > 0 || look.mOwnColours;
    if (pLook->mValid)
    {
        sPedLooks[key] = *pLook;
    }
    LogLine(
            "[render3d] ped look: block %d remap %d %s, scale %.2f, %d/6 colours, outfit 0x%x, tex %dx%d; shirt %.2f "
            "%.2f %.2f pants %.2f %.2f %.2f skin %.2f %.2f %.2f hair %.2f %.2f %.2f shoes %.2f %.2f %.2f sleeve %.2f "
            "%.2f %.2f vest %.2f %.2f %.2f gear %.2f %.2f %.2f\n",
            blockBase, static_cast<int>(pSprite->mRemap), look.mName[0] ? look.mName : "-", pLook->mScale, found,
            pLook->mOutfit, pTexture->field_E_width, pTexture->field_10_height, pLook->mColours[0][0],
            pLook->mColours[0][1], pLook->mColours[0][2], pLook->mColours[1][0], pLook->mColours[1][1],
            pLook->mColours[1][2], pLook->mColours[2][0], pLook->mColours[2][1], pLook->mColours[2][2],
            pLook->mColours[3][0], pLook->mColours[3][1], pLook->mColours[3][2], pLook->mColours[4][0],
            pLook->mColours[4][1], pLook->mColours[4][2], pLook->mColours[5][0], pLook->mColours[5][1],
            pLook->mColours[5][2], pLook->mColours[6][0], pLook->mColours[6][1], pLook->mColours[6][2],
            pLook->mColours[7][0], pLook->mColours[7][1], pLook->mColours[7][2]);
}

// The level's blocks, through MapRenderer itself: every block and every level goes through RenderBlockAt, whose
// triangles world3d stores instead of drawing. The pass over the blocks lives in world3d_bake.cpp, the one file that
// can include MapRenderer's headers next to the game's own.
// REG2_3D_CARDBG=<file>: the game's whole car table as JSON, for tools/regen_cars.py. It holds what a model cannot
// guess: the sprite its eight rotation frames start at, the footprint in pixels, the wheel and window offsets along
// the body, and the flags (truck cab, trailer, heavy). Measured from the data the game loaded. `num_doors` sits
// after the variable-length remap[] list, so it is read through its offset, as the table's loader does.
void DumpCarInfo(const char* pPath)
{
    if (!gGtx_0x106C)
    {
        return;
    }
    FILE* pFile = fopen(pPath, "w");
    if (!pFile)
    {
        LogLine("[render3d] car info: cannot write %s\n", pPath);
        return;
    }
    // The table is indexed by car_model_enum (0..86, with 9/15/20/43 unused): get_number_of_cars() is the number of
    // records (83), not the highest model id, so looping to it dropped the last four vehicles (Furore GT 83, Special
    // Agent Car 84, Hot Dog Dummy 4 85, Karma Bus 86).
    const int count = gGtx_0x106C->get_number_of_cars();
    const int modelMax = 87; // car_model_enum::none
    bool first = true;
    fprintf(pFile, "{\"cars\":[");
    for (int i = 0; i < modelMax; i++)
    {
        const car_info* pInfo = gGtx_0x106C->get_car_info_4BF1F0(static_cast<u8>(i));
        if (!pInfo)
        {
            continue;
        }
        const int doors = *(reinterpret_cast<const unsigned char*>(pInfo) + pInfo->num_remaps + 0xE);
        // Where the game puts a passenger at this car's doors: [count][door_info{rx, ry}...] right after the door
        // count, in pixels from the car's centre (x right, y towards the front). The model builder hangs the door
        // panels there, so a door that opens in the 3D view opens where the game lets a pedestrian in.
        const unsigned char* pDoorData = gGtx_0x106C->get_car_door_data(static_cast<u8>(i));
        char doorText[256];
        doorText[0] = '\0';
        if (pDoorData)
        {
            const int doorCount = pDoorData[0];
            size_t used = 0;
            for (int d = 0; d < doorCount && used + 16 < sizeof(doorText); d++)
            {
                const s8 rx = static_cast<s8>(pDoorData[1 + d * 2]);
                const s8 ry = static_cast<s8>(pDoorData[2 + d * 2]);
                used += static_cast<size_t>(snprintf(doorText + used, sizeof(doorText) - used, "%s[%d,%d]",
                                                     d ? "," : "", rx, ry));
            }
        }
        // The lamps' pixels, straight from the deltas the game draws them from (delta 6 is the lit headlight, the
        // second call is its mirrored side).
        s8 lpx[2] = {0, 0}, lpy[2] = {0, 0};
        int haveLamp[2] = {0, 0};
        for (int side = 0; side < 2; side++)
        {
            haveLamp[side] = PortLights::LampPixel(pInfo->sprite, 6, side == 1, lpx[side], lpy[side]) ? 1 : 0;
        }
        fprintf(pFile,
                "%s\n {\"lamp_px\": [[%d,%d,%d],[%d,%d,%d]], \"car\": %d, \"sprite\": %d, \"w\": %d, \"h\": %d, "
                "\"model\": %d, \"passengers\": %d, "
                "\"wreck\": %d, \"rating\": %d, \"front_wheel\": %d, \"rear_wheel\": %d, "
                "\"front_window\": %d, \"rear_window\": %d, \"doors\": %d, \"remaps\": %d, "
                "\"flags\": %d, \"flags2\": %d, \"door_px\": [%s]}",
                first ? "" : ",", haveLamp[0], lpx[0], lpy[0], haveLamp[1], lpx[1], lpy[1], i, pInfo->sprite,
                pInfo->w, pInfo->h, pInfo->model, pInfo->passengers,
                pInfo->wreck, pInfo->rating, pInfo->front_wheel_offset, pInfo->rear_wheel_offset,
                pInfo->front_window_offset, pInfo->rear_window_offset, doors, pInfo->num_remaps, pInfo->info_flags,
                pInfo->info_flags_2, doorText);
        first = false;
    }
    fprintf(pFile, "\n]}\n");
    fclose(pFile);
    LogLine("[render3d] car info: %d cars written to %s\n", count, pPath);
}

void BakeWorld()
{
    if (sWorldBaked || sWorldFailed)
    {
        return;
    }
    if (!PortWorldBake::Bake())
    {
        return;
    }
    sWorldBaked = PortWorld3D::Build(PortPass3D::Funcs(), LoadTilePixels);
    sWorldFailed = !sWorldBaked;
    InvalidateLampShadowTiles();
    LogLine("[render3d] world baked: %d triangles, %d tiles\n", PortWorld3D::Triangles(), PortWorld3D::TileCount());
}
} // namespace

void Load(const char* pGameFolder)
{
    // The addons are looked for rather than assumed: the game folder (which the port enters), the folders above and
    // below it, the executable's own folder, and whatever REG2_3D_ADDONS names. A shortcut, a launch from the data
    // folder and a launch from the per-user folder all have to find them, because the 3D view is the models.
    int roots = 0;
    const char* candidates[8];
    if (const char* pEnv = getenv("REG2_3D_ADDONS"))
    {
        candidates[roots++] = pEnv;
    }
    candidates[roots++] = ".";
    candidates[roots++] = "..";
    candidates[roots++] = "../..";
    if (pGameFolder && pGameFolder[0])
    {
        candidates[roots++] = pGameFolder;
    }
    static char base[1024];
    if (const char* pBase = SDL_GetBasePath())
    {
        snprintf(base, sizeof(base), "%s", pBase);
        candidates[roots++] = base;
    }
    for (int i = 0; i < roots && PortModels3D::Count() <= 0; i++)
    {
        const int found = PortModels3D::SearchAndLoad(candidates[i], 3);
        if (found > 0)
        {
            LogLine("[render3d] addons found from %s: %d models\n", candidates[i], found);
        }
    }
    sLoaded = PortModels3D::Count() > 0;
    if (!sLoaded)
    {
        // No models at all: the sprites stand in, so the layer still goes away and nothing turns invisible or leaves
        // its 2D shadow behind. The line is loud on purpose: this is a missing folder, not a mode.
        PortModels3DDraw::SetSpritesInsteadOfModels(true);
        LogLine("[render3d] no models under any addons folder: sprite stand-ins (set REG2_3D_ADDONS=<addons folder>)\n");
    }
    LogLine("[render3d] models: %d from %s; sprite stand-ins %s\n", PortModels3D::Count(),
            PortModels3D::AddonsDirectory() ? PortModels3D::AddonsDirectory() : "(none)",
            PortModels3DDraw::SpritesInsteadOfModels() ? "yes" : "no");
    // Every vehicle in the game's car table must have its model: a missing file would otherwise only show up as a
    // sprite billboard in traffic, which is hard to name from a screenshot. The missing ids go in the log.
    if (sLoaded && gGtx_0x106C)
    {
        int inTable = 0;
        int missing = 0;
        char missingIds[256];
        missingIds[0] = 0;
        for (int i = 0; i < car_model_enum::none; i++)
        {
            if (!gGtx_0x106C->get_car_info_4BF1F0(static_cast<u8>(i)))
            {
                continue;
            }
            inTable++;
            if (PortModels3D::FindCar(i) < 0)
            {
                missing++;
                if (missing <= 16)
                {
                    char one[16];
                    snprintf(one, sizeof(one), "%s%d", missing == 1 ? "" : ",", i);
                    strncat(missingIds, one, sizeof(missingIds) - strlen(missingIds) - 1);
                }
            }
        }
        LogLine("[render3d] car models: %d vehicles in the table, %d without a model%s%s\n", inTable, missing,
                missing ? ": " : "", missingIds);
    }
}

bool Available()
{
    return sLoaded;
}

bool TppActive()
{
    return sTppOn;
}

bool TopDown3D()
{
    return sTopDown3D;
}

float ViewBoundsExtra()
{
    if (!sTppOn || !sWorldBaked || !PortWorld3D::HasGeometry() || !PortPass3D::Ready() ||
        PortWorld3D::Capturing() || getenv("REG2_3D_DRAW2D"))
    {
        return 0.0f;
    }
    const char* pCells = getenv("REG2_3D_VIEWBOX");
    const float cells = pCells && *pCells ? static_cast<float>(atof(pCells)) : 12.0f;
    return cells > 0.0f ? cells : 0.0f;
}

bool SkipsWorld2D()
{
    // The bake's capture reads the tiles the game draws, so it is never skipped; REG2_3D_DRAW2D=1 keeps the 2D
    // picture for a measurement of what the skip saves (see REG2_3D_PROF in frame_loop.cpp). Turn 355 / 486: the
    // top-down view is drawn by the 3D pipeline in both back-ends, so the game's tiles are skipped there too — only
    // while the 3D world and pass are really there to replace them (otherwise the classic 2D frame stays).
    const bool topDown = sTopDown3D && sWorldBaked && PortWorld3D::HasGeometry() && PortPass3D::Ready();
    return (sTppOn || topDown) && !PortWorld3D::Capturing() && !getenv("REG2_3D_DRAW2D");
}

void SetView3D(bool on)
{
    // The GAME menu switch has no camera dive: the veil is what covers the swap of the two pictures there.
    if (sView3DOn >= 0 && ((sView3DOn == 1) != on))
    {
        sVeilAfter = 1.0f;
        // Land the view change's clock on the chosen view's own end pose: a swoop left at 0 (a climb back to 2D
        // that was interrupted) would otherwise hold the 3D camera in the top-down pose and the dissolve on sprites.
        sSwoop = on ? 1.0f : 0.0f;
        sSwoopDir = 0;
    }
    sView3DOn = on ? 1 : 0;
    sTppOn = on;
}

float ViewTransitionVeil()
{
    // REG2_3D_VEIL=<0..1>: measurement override — 0 turns the veil off (the drawings and shots are the plain
    // frames), any other value holds it at that strength so the look can be judged on one hidden frame.
    if (const char* pVeil = getenv("REG2_3D_VEIL"))
    {
        const float v = static_cast<float>(atof(pVeil));
        return v <= 0.0f ? 0.0f : (v >= 1.0f ? 1.0f : v);
    }
    float before = 0.0f;
    if (sSwoopDir < 0)
    {
        // Climbing back up: the veil builds over the last kVeilBeforeSpan of the dive, to 1 at the swap.
        float k = 1.0f - sSwoop / kVeilBeforeSpan;
        k = k < 0.0f ? 0.0f : (k > 1.0f ? 1.0f : k);
        before = k * k * (3.0f - 2.0f * k);
    }
    return sVeilAfter > before ? sVeilAfter : before;
}

// The 2D <-> 3D view change's 3D model fade in, 0 the game's sprites .. 1 the 3D models: it comes in over
// [kSwapModelInStart, kSwapModelInEnd] of the swoop, after the sprite card has already faded out
// (ViewTransitionSpriteFade). The top-down end of the swoop is the 2D picture (the sprites as billboards from the
// game's own top-down pose), so a body starts as its game sprite and arrives as its 3D model once the camera has
// tilted enough for the flat cards to stop matching the top-down frame. Staggered rather than a cross-fade: a
// cross-fade drew every body twice at the same time (a card and a model in one place, a ghost), and a hard cut on
// one frame popped. Both directions use the same curves (on the climb the model leaves first, then the card
// returns).
float ViewTransitionModelBlend()
{
    // REG2_3D_MODELBLEND=<0..1>: the old cross-fade kept as a still tool — holds the blend at that point (0 sprites,
    // 1 models) instead of following the swoop.
    if (const char* pBlend = getenv("REG2_3D_MODELBLEND"))
    {
        const float v = static_cast<float>(atof(pBlend));
        return v <= 0.0f ? 0.0f : (v >= 1.0f ? 1.0f : v);
    }
    float k = (sSwoop - kSwapModelInStart) / (kSwapModelInEnd - kSwapModelInStart);
    k = k < 0.0f ? 0.0f : (k > 1.0f ? 1.0f : k);
    return k * k * (3.0f - 2.0f * k);
}

// The game-sprite card's own alpha for the view change (1 the full card .. 0 gone): it fades out over
// [kSwapSpriteOutStart, kSwapSpriteOutEnd] of the swoop, before the cards would stand up and before the model
// starts to come in (ViewTransitionModelBlend), so a body dissolves away and then arrives instead of being cut
// from a sprite straight to a model on one frame.
float ViewTransitionSpriteFade()
{
    if (const char* pBlend = getenv("REG2_3D_MODELBLEND"))
    {
        const float v = static_cast<float>(atof(pBlend));
        const float blend = v <= 0.0f ? 0.0f : (v >= 1.0f ? 1.0f : v);
        return 1.0f - blend;
    }
    float k = (kSwapSpriteOutEnd - sSwoop) / (kSwapSpriteOutEnd - kSwapSpriteOutStart);
    k = k < 0.0f ? 0.0f : (k > 1.0f ? 1.0f : k);
    return k * k * (3.0f - 2.0f * k);
}

// The view change's screen defocus, 0 off .. 1 the radius the renderer draws (gl_renderer.cpp): a bell over the
// swoop centred on the gap between the sprite card leaving and the model arriving, so the blur is at its widest on
// the frames neither body is drawn and the camera's tilt keeps the eye busy. Both directions use the same bell.
float ViewTransitionBlur()
{
    // REG2_3D_BLUR=<0..1>: measurement override — holds the defocus at that strength for a still.
    if (const char* pBlur = getenv("REG2_3D_BLUR"))
    {
        const float v = static_cast<float>(atof(pBlur));
        return v <= 0.0f ? 0.0f : (v >= 1.0f ? 1.0f : v);
    }
    float k = 1.0f - fabsf(sSwoop - kSwapBlurCentre) / kBlurSpan;
    k = k < 0.0f ? 0.0f : (k > 1.0f ? 1.0f : k);
    return k * k * (3.0f - 2.0f * k);
}

bool Focus(float* pX, float* pY, float* pZ)
{
    if (!sFocusValid)
    {
        return false;
    }
    if (pX) *pX = sFocus[0];
    if (pY) *pY = sFocus[1];
    if (pZ) *pZ = sFocus[2];
    return true;
}

float CameraYaw()
{
    // The angle the camera is actually looking along (its own smoothing and the wall slide, see BuildCamera), so the
    // aim and the keys' frame agree with the picture instead of leading it.
    return (sViewReady ? sViewYaw : sYaw) + sYawFit;
}

namespace
{
// The 3D view's projection of a world point into the game's own HUD pixels. Everything the game anchors to a place
// on the screen (the mission arrow, the score popups) goes through the top-down camera's own projection
// (ProjectWorldToScreen_Hud_4B90E0 in Hud.cpp); the 3D view's arrow has to land in the same pixels.
bool ProjectToHud(const PortPass3D::Camera& camera, const float* pWorld, float* pX, float* pY)
{
    if (!gViewCamera || !camera.mValid || camera.mTanHalfFov <= 0.0f || camera.mAspect <= 0.0f)
    {
        return false;
    }
    const float rx = pWorld[0] - camera.mEye.mX;
    const float ry = pWorld[1] - camera.mEye.mY;
    const float rz = pWorld[2] - camera.mEye.mZ;
    const float z = rx * camera.mFwd.mX + ry * camera.mFwd.mY + rz * camera.mFwd.mZ;
    if (z <= 0.05f) // behind the camera, or on it
    {
        return false;
    }
    const float x = rx * camera.mRight.mX + ry * camera.mRight.mY + rz * camera.mRight.mZ;
    const float y = rx * camera.mUp.mX + ry * camera.mUp.mY + rz * camera.mUp.mZ;
    const float ndcX = x / (z * camera.mTanHalfFov * camera.mAspect);
    const float ndcY = y / (z * camera.mTanHalfFov);
    *pX = (ndcX * 0.5f + 0.5f) * static_cast<float>(gViewCamera->mScreenPxWidth);
    *pY = (0.5f - ndcY * 0.5f) * static_cast<float>(gViewCamera->mScreenPxHeight);
    return true;
}
} // namespace

// The car the crosshair rests on, for the HUD's little picture of it above the radar. Every car the 3D view
// registers this frame is noted with the sprite the game drew it from and the box its model fills, so the ray
// through the middle of the screen can be tested against the cars as the picture shows them, not against the
// game's own top-down aim (which has no z and no notion of looking at a roof from behind).
namespace
{
struct AimCar
{
    s32 mType, mSprite, mPalette, mRemap;
    float mX, mY, mZ, mAngle;
    // Model bounds in level axes at scale 1: x and y on the map, z up (the glTF y/z turn the model shader makes).
    float mMin[3], mMax[3];
};
// Sprites the game drew this frame (HideSprite handled them): the object pass below must not draw them twice.
std::vector<const void*> sSpritesSeen;
const int kAimCars = 64;
const float kAimCarPad = 0.06f;
const float kAimCarRange = 28.0f;
AimCar sAimCars[kAimCars];
int sAimCarCount;
AimCar sAimedCar;
bool sAimedCarValid;
} // namespace

static void NoteTppCar(const Sprite* pSprite, int model, float x, float y, float z, float angle)
{
    if (!pSprite || sAimCarCount >= kAimCars)
    {
        return;
    }
    const PortModels3D::Model* pModel = PortModels3D::Get(model);
    if (!pModel || pModel->mMeshes.empty())
    {
        return;
    }
    float lo[3] = {1e30f, 1e30f, 1e30f};
    float hi[3] = {-1e30f, -1e30f, -1e30f};
    for (size_t m = 0; m < pModel->mMeshes.size(); m++)
    {
        const PortModels3D::Mesh& mesh = pModel->mMeshes[m];
        for (int a = 0; a < 3; a++)
        {
            if (mesh.mMin[a] < lo[a])
            {
                lo[a] = mesh.mMin[a];
            }
            if (mesh.mMax[a] > hi[a])
            {
                hi[a] = mesh.mMax[a];
            }
        }
    }
    if (lo[0] > hi[0])
    {
        return;
    }
    AimCar& car = sAimCars[sAimCarCount++];
    car.mType = pSprite->mSpriteTypeEnum;
    car.mSprite = pSprite->mTypeSpriteIdx;
    car.mPalette = pSprite->mPaletteType;
    car.mRemap = pSprite->mRemap;
    car.mX = x, car.mY = y, car.mZ = z;
    car.mAngle = angle;
    // glTF is Y up and the level Z up: the shader's (x, -z, y) turn, then the sprite's own scale.
    car.mMin[0] = lo[0] * kCarScale - kAimCarPad;
    car.mMax[0] = hi[0] * kCarScale + kAimCarPad;
    car.mMin[1] = -hi[2] * kCarScale - kAimCarPad;
    car.mMax[1] = -lo[2] * kCarScale + kAimCarPad;
    car.mMin[2] = lo[1] * kCarScale - kAimCarPad;
    car.mMax[2] = hi[1] * kCarScale + kAimCarPad;
}

// True when the ray from the eye along `pDir` (the middle of the screen) meets the car's box within `pOut` cells.
static bool RayMeetsAimCar(const AimCar& car, const float* pEye, const float* pDir, float* pOut)
{
    // Into the car's own frame: the shader turns the box by its angle about the up axis.
    const float c = cosf(car.mAngle), s = sinf(car.mAngle);
    const float ex = pEye[0] - car.mX, ey = pEye[1] - car.mY;
    const float ox = ex * c - ey * s, oy = ex * s + ey * c, oz = pEye[2] - car.mZ;
    const float dx = pDir[0] * c - pDir[1] * s, dy = pDir[0] * s + pDir[1] * c, dz = pDir[2];
    const float o[3] = {ox, oy, oz};
    const float d[3] = {dx, dy, dz};
    float t0 = 0.0f, t1 = kAimCarRange;
    for (int a = 0; a < 3; a++)
    {
        if (fabsf(d[a]) < 1e-6f)
        {
            if (o[a] < car.mMin[a] || o[a] > car.mMax[a])
            {
                return false;
            }
            continue;
        }
        // `near`/`far` are empty macros in MinGW's minwindef.h (reachable through the Win32 headers this file pulls
        // in on Windows), so the slab bounds are `tNear`/`tFar`.
        float tNear = (car.mMin[a] - o[a]) / d[a];
        float tFar = (car.mMax[a] - o[a]) / d[a];
        if (tNear > tFar)
        {
            const float swap = tNear;
            tNear = tFar;
            tFar = swap;
        }
        if (tNear > t0)
        {
            t0 = tNear;
        }
        if (tFar < t1)
        {
            t1 = tFar;
        }
        if (t0 > t1)
        {
            return false;
        }
    }
    *pOut = t0;
    return true;
}

// A frame that does not get as far as the camera leaves no aim behind and no notes to pile up in the next one.
static void ResetAimedCar()
{
    sAimCarCount = 0;
    sAimedCarValid = false;
    sSpritesSeen.clear();
}

// Which car the middle of the screen is on, once the game has drawn its sprites and the cars are all noted.
static void ResolveAimedCar(const PortPass3D::Camera& camera)
{
    sAimedCarValid = false;
    // The note list holds this frame's cars; the next frame starts empty (HideSprite fills it again).
    if (camera.mValid && sAimCarCount > 0)
    {
        const float eye[3] = {camera.mEye.mX, camera.mEye.mY, camera.mEye.mZ};
        const float dir[3] = {camera.mFwd.mX, camera.mFwd.mY, camera.mFwd.mZ};
        float best = kAimCarRange;
        for (int i = 0; i < sAimCarCount; i++)
        {
            float t = 0.0f;
            if (RayMeetsAimCar(sAimCars[i], eye, dir, &t) && t < best)
            {
                best = t;
                sAimedCar = sAimCars[i];
                sAimedCarValid = true;
            }
        }
    }
    if (const char* pDbg = getenv("REG2_3D_AIMDBG"))
    {
        static int sLast = -1;
        const int now = sAimedCarValid ? static_cast<int>(sAimedCar.mSprite) : -1;
        if (now != sLast)
        {
            sLast = now;
            LogLine("[aimdbg] aimed car sprite %d (type %d, palette %d)\n", sAimedCarValid ? sAimedCar.mSprite : -1,
                    sAimedCarValid ? sAimedCar.mType : -1, sAimedCarValid ? sAimedCar.mPalette : -1);
        }
        // The note list is worth reading before it is dropped: it says whether there was anything to aim at at all.
        static Uint64 sNextDump;
        const Uint64 nowMs = SDL_GetTicks();
        if (nowMs >= sNextDump)
        {
            sNextDump = nowMs + 1000;
            LogLine("[aimdbg] %d cars noted\n", sAimCarCount);
            for (int i = 0; i < sAimCarCount; i++)
            {
                LogLine("[aimdbg]   car %d sprite %d at %.2f %.2f %.2f angle %.2f box y %.2f..%.2f z %.2f..%.2f\n", i,
                        (int)sAimCars[i].mSprite, sAimCars[i].mX, sAimCars[i].mY, sAimCars[i].mZ, sAimCars[i].mAngle,
                        sAimCars[i].mMin[1], sAimCars[i].mMax[1], sAimCars[i].mMin[2], sAimCars[i].mMax[2]);
            }
        }
    }
    sAimCarCount = 0;
}

bool TppAimedCarSprite(int* pType, short* pSprite, int* pPalette, short* pRemap)
{
    if (!sAimedCarValid)
    {
        return false;
    }
    if (pType)
    {
        *pType = sAimedCar.mType;
    }
    if (pSprite)
    {
        *pSprite = static_cast<s16>(sAimedCar.mSprite);
    }
    if (pPalette)
    {
        *pPalette = sAimedCar.mPalette;
    }
    if (pRemap)
    {
        *pRemap = static_cast<s16>(sAimedCar.mRemap);
    }
    return true;
}

bool TppArrow(const float* pTarget, const float* pCharacter, float* pScreenX, float* pScreenY, float* pSin,
              float* pCos)
{
    const PortPass3D::Camera& camera = PortPass3D::GetCamera();
    if (!gViewCamera || !camera.mValid || !pTarget || !pCharacter)
    {
        return false;
    }
    // How close the target has to be: the top-down arrow is a ring around the character that points the way from
    // anywhere on the map, but this view already shows the street the target stands in, and a marker drawn over a
    // building two districts away is only something in front of the picture. REG2_3D_ARROW_RANGE sets it in cells.
    static const float sRange = [] {
        const char* pSwitch = getenv("REG2_3D_ARROW_RANGE");
        const float value = pSwitch && *pSwitch ? static_cast<float>(atof(pSwitch)) : 30.0f;
        return value > 0.0f ? value : 30.0f;
    }();
    const float dx = pTarget[0] - pCharacter[0];
    const float dy = pTarget[1] - pCharacter[1];
    const float dz = pTarget[2] - pCharacter[2];
    const float distSq = dx * dx + dy * dy + dz * dz; // not `far`: a Win32 macro (minwindef.h) on Windows
    // REG2_3D_ARROWDBG=1: why the arrow is where it is, on every change of state. A marker that does not show up is
    // out of reach, behind the camera or off the screen, and the three look the same on a screenshot.
    const auto report = [pTarget](int state, const char* pWhat) {
        if (!getenv("REG2_3D_ARROWDBG"))
        {
            return;
        }
        // One line per arrow and state: the frame's arrows are serviced one after the other, so a single "last" slot
        // would print every one of them on every frame.
        struct Seen
        {
            float mX, mY;
            int mState;
        };
        static Seen sSeen[8];
        static int sNext;
        for (int i = 0; i < 8; i++)
        {
            if (sSeen[i].mState == state && fabsf(sSeen[i].mX - pTarget[0]) < 0.01f &&
                fabsf(sSeen[i].mY - pTarget[1]) < 0.01f)
            {
                return;
            }
        }
        sSeen[sNext] = {pTarget[0], pTarget[1], state};
        sNext = (sNext + 1) % 8;
        fprintf(stderr, "[arrow] target %.2f %.2f %.2f: %s\n", pTarget[0], pTarget[1], pTarget[2], pWhat);
    };
    if (distSq > sRange * sRange)
    {
        char text[64];
        snprintf(text, sizeof(text), "%.1f cells off, over the %.0f of its range: hidden", sqrtf(distSq), sRange);
        report(0, text);
        return false;
    }
    float tx = 0.0f, ty = 0.0f;
    if (!ProjectToHud(camera, pTarget, &tx, &ty))
    {
        report(1, "behind the camera: hidden");
        return false;
    }
    if (tx < 0.0f || tx > static_cast<float>(gViewCamera->mScreenPxWidth) || ty < 0.0f ||
        ty > static_cast<float>(gViewCamera->mScreenPxHeight))
    {
        char text[96];
        snprintf(text, sizeof(text), "off the screen at %.1f,%.1f: hidden", tx, ty);
        report(2, text);
        return false;
    }
    {
        char text[96];
        snprintf(text, sizeof(text), "%.1f cells away, shown at %.1f,%.1f", sqrtf(distSq), tx, ty);
        report(3, text);
    }
    float cx = static_cast<float>(gViewCamera->mScreenPxWidth) * 0.5f;
    float cy = static_cast<float>(gViewCamera->mScreenPxHeight) * 0.5f;
    ProjectToHud(camera, pCharacter, &cx, &cy); // the character is normally on screen; the middle of it will do if not
    // The arrow's own up axis in screen pixels, the direction the top-down arrow points in as well: from the
    // character towards the target, so a marker on the target still says which way the target lies.
    const float sx = tx - cx;
    const float sy = ty - cy;
    const float len = sqrtf(sx * sx + sy * sy);
    if (len < 1.0f)
    {
        *pSin = 0.0f;
        *pCos = 1.0f;
    }
    else
    {
        // Ang16's rotation maps the sprite's up (0,-1) to (-sin, -cos): the HUD turns these two into its own angle.
        *pSin = -sx / len;
        *pCos = -sy / len;
    }
    *pScreenX = tx;
    *pScreenY = ty;
    return true;
}

// The sprite layer of the 3D view: every sprite the game draws this frame is replaced by its model and its 2D quad —
// and the offset shadow the game draws under it — never reaches the screen. The instance is registered here, inside the
// game's own draw, so the position, the facing and the animation frame are the ones the top-down view would use:
// the two views share the game's logic and differ only in how the frame is rendered.
// A pedestrian that is no longer on its feet: killed, knocked down, lying there or on the way down. The game keeps a
// sprite for the body, so without this the 3D view stood the model back up where it fell.
bool PedIsDown(Char* pChar)
{
    if (pChar->mPedState1 == ped_state_1::dead_9 || pChar->mPedState1 == ped_state_1::immobilized_8)
    {
        return true;
    }
    switch (pChar->mPedState2)
    {
        case ped_state_2::ped2_dead_15:
        case ped_state_2::lying_on_floor_22:
        case ped_state_2::knocked_down_25:
        case ped_state_2::knocked_fatal_26:
        case ped_state_2::falling_19:
            return true;
        default:
            break;
    }
    // The animation state is what the game chooses the sprite's pose from, and the ped states above miss the
    // ordinary knock-downs: a body hit by a car, a punch or a blast goes through Knocked_Down_Hit_Front/Behind or
    // straight into a lying pose while ped_state_2 is still 'knocked_recover_24' (which restores the state it had
    // before) — the top-down sprite lies on the road and the 3D body stood there. The lying poses are the frames
    // the game's ped block draws the body flat with (see the offsets read in the body's own branch).
    switch (pChar->mAnimationState)
    {
        case Char_Anim_state::Lying_On_Floor_10:
        case Char_Anim_state::Normal_Fall_11:
        case Char_Anim_state::Lethal_Fall_12:
        case Char_Anim_state::Lying_Pose_13:
        case Char_Anim_state::Lying_Pose_14:
        case Char_Anim_state::Knocked_Down_Hit_Front_15:
        case Char_Anim_state::Knocked_Down_Hit_Behind_16:
        case Char_Anim_state::Lying_Pose_19:
        case Char_Anim_state::Lying_Pose_20:
        case Char_Anim_state::Charred_Corpse_21:
            return true;
        default:
            return false;
    }
}

// The flamethrower's stream: Particle_4C state 31 walks its sprite through the fifteen flame frames
// (mDef112BaseSpriteIdx + 73..88, each a tall thin puff drawn upright in the top-down view). In 3D they are the
// stream's particles, not ordinary billboards — drawn as lit cut-outs they cover the shooter with a dark wall
// instead of reading as a jet.
bool IsFlameStreamSprite(Sprite* pSprite)
{
    if (!pSprite || pSprite->mSpriteTypeEnum != sprite_types_enum::code_obj2_8 || !gObjectDefinitions)
    {
        return false;
    }
    const s32 frame = pSprite->mTypeSpriteIdx - gObjectDefinitions->mDef112BaseSpriteIdx;
    return frame >= 73 && frame <= 88;
}

// The game's own particle sprites the 3D view replaces with the port's effect quads: the water cannon's jet and
// splash (code_obj2 frames 111..123 and 132) and the explosion / flame bursts (20..36, 56..72, 147..163, 37..40,
// 96). Frames 197..204 are the muzzle flash (Particle_4C state 40/41): placeholder squares the top-down view draws at
// the gun, and the 3D view as a flash at the muzzle. Returns the effect slot (0 smoke, 1 fire, 2 spark, 3 water,
// 4 flash) or -1.
int EffectSlotForParticleSprite(Sprite* pSprite, int* pFrame)
{
    if (!pSprite || pSprite->mSpriteTypeEnum != sprite_types_enum::code_obj2_8 || !gObjectDefinitions)
    {
        return -1;
    }
    const int frame = pSprite->mTypeSpriteIdx - gObjectDefinitions->mDef112BaseSpriteIdx;
    if (pFrame)
    {
        *pFrame = frame;
    }
    if ((frame >= 111 && frame <= 123) || frame == 132)
    {
        return 3;
    }
    if ((frame >= 20 && frame <= 36) || (frame >= 56 && frame <= 72) || (frame >= 147 && frame <= 163))
    {
        return 1;
    }
    if (frame >= 37 && frame <= 40)
    {
        return 4;
    }
    // The muzzle flash: the shot's particle walks its sprite over four frames (197..200 on a ped, 201..204 on a
    // car's guns), one game tick each.
    if (frame >= 197 && frame <= 204)
    {
        return 4;
    }
    if (frame == 96)
    {
        return 1;
    }
    return -1;
}

// One quad of the shared particle layer for a game particle sprite the port replaces (turn 626): the explosion
// fireball and flash, the water cannon's jet and splash and the muzzle flash. The description lives here once for
// every view — HideSprite calls it in the 3D views and in the classic top-down frame, and the quad goes to
// PortParticles (port/src/particles.cpp): an effect quad of the texture in 3D, a screen quad of the same texture in
// the 2D view.
bool ParticleQuadForSprite(Sprite* p, PortParticles::Quad* q)
{
    int particleFrame = -1;
    const int slot = EffectSlotForParticleSprite(p, &particleFrame);
    if (slot < 0 || !p->mpVisualShape)
    {
        return false;
    }
    const float sx = ToF(p->mXy.x), sy = ToF(p->mXy.y), sz = SpriteZ(p) + 0.22f;
    const float w = ToF(p->mpVisualShape->mWidth), h = ToF(p->mpVisualShape->mHeight);
    const float size = w > h ? w : h;
    const float angle = ToF(p->mRotation.rValue) * kAng16ToRadians;
    q->mX = sx;
    q->mY = sy;
    q->mZ = sz;
    q->mWidth = size;
    q->mHeight = size;
    q->mAngle = angle;
    q->mColour[0] = 1.0f;
    q->mColour[1] = 0.72f;
    q->mColour[2] = 0.30f;
    q->mColour[3] = 0.85f;
    q->mTexture = static_cast<u8>(slot);
    q->mAdditive = true;
    q->mFlat = false;
    q->mNoDepth = false;
    if (slot == 3)
    {
        const float t = (particleFrame >= 111 && particleFrame <= 123) ? (particleFrame - 111) / 12.0f : 0.7f;
        const float s = particleFrame == 132 ? 0.42f : 0.13f + 0.30f * t;
        q->mColour[0] = 0.70f;
        q->mColour[1] = 0.87f;
        q->mColour[2] = 1.0f;
        q->mColour[3] = particleFrame == 132 ? 0.50f : 0.55f * (1.0f - 0.55f * t);
        q->mWidth = s;
        q->mHeight = s;
    }
    else if (slot == 4)
    {
        q->mColour[0] = 1.0f;
        q->mColour[1] = 0.92f;
        q->mColour[2] = 0.70f;
        q->mColour[3] = 0.85f;
        if (particleFrame >= 197 && particleFrame <= 204)
        {
            // The muzzle flash: a warm star at the end of the barrel, opening and fading over the four frames the
            // shot's particle walks through. It is drawn over the shooter (from behind him the gun and the arms
            // hide a depth-tested flash entirely), and it is placed at the gun's own muzzle: the particle this
            // sprite belongs to carries the shooter it came from (`mpSprite`), and the renderer recorded where
            // that body's weapon ends when it drew him. The old placement was a guessed offset under the sprite
            // (-7 cm to the side, 6 cm up), which put the flash at the body's belly whatever the arm was doing.
            const int flashFrame = particleFrame >= 201 ? particleFrame - 201 : particleFrame - 197;
            const float t = static_cast<float>(flashFrame) * (1.0f / 3.0f);
            const float s = 0.18f + 0.16f * t;
            float fx = sx + -0.07f * cosf(angle) + 0.02f * sinf(angle);
            float fy = sy + 0.07f * sinf(angle) + 0.02f * cosf(angle);
            float fz = sz + 0.16f;
            bool atMuzzle = false;
            if (gParticle_4C_Pool)
            {
                for (Particle_4C* pPart = gParticle_4C_Pool->GetFirstUsed(); pPart; pPart = pPart->mpNext)
                {
                    if (pPart->mpOwnSprite != p)
                    {
                        continue;
                    }
                    float muzzle[3];
                    if (pPart->mpSprite && PortModels3DDraw::PedMuzzle(pPart->mpSprite, muzzle))
                    {
                        fx = muzzle[0];
                        fy = muzzle[1];
                        fz = muzzle[2];
                        atMuzzle = true;
                    }
                    break;
                }
            }
            q->mColour[1] = 0.94f;
            q->mColour[2] = 0.62f;
            q->mColour[3] = 1.0f - 0.55f * t;
            // At the muzzle the star reads bigger against the barrel than the guessed one did off the belly.
            const float flashSize = atMuzzle ? s * 1.15f : s;
            q->mX = fx;
            q->mY = fy;
            q->mZ = fz;
            q->mWidth = flashSize;
            q->mHeight = flashSize;
            q->mAngle = 0.0f;
            q->mNoDepth = true;
        }
        else
        {
            // The explosion flash (frames 37..40, Particle_4C state 29): the star opens and thins over its four
            // frames instead of holding one size and one alpha (turn 574).
            const float t = (particleFrame >= 37 && particleFrame <= 40) ? (particleFrame - 37) / 3.0f : 0.0f;
            const float s = (size > 0.10f ? size : 0.25f) * (2.0f + 0.5f * t);
            q->mColour[3] = 0.95f - 0.45f * t;
            q->mWidth = s;
            q->mHeight = s;
            q->mAngle = t * 0.5f;
        }
    }
    else
    {
        // The explosion fireball walks a 17-frame sequence (20..36, 56..72, 147..163): white-hot at the start,
        // orange and boiling through the middle, deep red and thin as it dies, turning with time (turn 574).
        // Frame 96 is the single-frame burst and keeps its own size and alpha.
        float t = -1.0f;
        if (particleFrame >= 20 && particleFrame <= 36)
        {
            t = (particleFrame - 20) / 16.0f;
        }
        else if (particleFrame >= 56 && particleFrame <= 72)
        {
            t = (particleFrame - 56) / 16.0f;
        }
        else if (particleFrame >= 147 && particleFrame <= 163)
        {
            t = (particleFrame - 147) / 16.0f;
        }
        const float s = particleFrame == 96 ? 0.28f : (size > 0.08f ? size : 0.30f) * 1.9f;
        q->mWidth = s;
        q->mHeight = s;
        if (t >= 0.0f)
        {
            const float heat = 1.0f - t;
            q->mColour[0] = 1.0f;
            q->mColour[1] = 0.35f + 0.58f * heat * heat;
            q->mColour[2] = 0.06f + 0.66f * heat * heat * heat;
            const float in = t < 0.12f ? 0.60f + 3.3f * t : 1.0f;
            q->mColour[3] = (0.95f * heat + 0.10f) * in;
            q->mAngle = angle + t * 1.9f;
        }
        else
        {
            q->mColour[3] = 0.60f;
        }
    }
    return true;
}

// Cigarette smoke: ParticleManager::SpawnCigaretteSmokePuff walks two tiny sprites — `mDef112BaseSpriteIdx + 3`
// (the wisp held where he is smoking) and `+ 17` (the puff that climbs a tick at a time). In the top-down view that
// climb is along z, which the 2D picture cannot show, so the art ends up as 2x3 pixel dots at the smoker's own
// position; in 3D the same z became a column of hard little dots climbing two and a half cells into the sky. They
// are drawn as soft smoke wisps instead: the game's own positions and timing, kept to a hand's height over the
// smoker and thinning out as they rise. The height each puff started from is remembered for its sprite (the game
// only ever adds to it), so the lift does not depend on which floor the smoker is standing on. True when the sprite
// is one of the two (q filled in; alpha 0 when the wisp has thinned out and nothing is to be drawn).
bool CigaretteQuadForSprite(Sprite* p, PortParticles::Quad* q)
{
    if (p->mSpriteTypeEnum != sprite_types_enum::code_obj2_8 || !gObjectDefinitions)
    {
        return false;
    }
    const s32 cigFrame = p->mTypeSpriteIdx - gObjectDefinitions->mDef112BaseSpriteIdx;
    if (cigFrame != 3 && cigFrame != 17)
    {
        return false;
    }
    struct CigPuff
    {
        const Sprite* mpSprite;
        float mBaseZ;
        Uint64 mSeenMs;
    };
    static CigPuff sPuffs[64];
    const Uint64 nowMs = SDL_GetTicks();
    const float z = SpriteZ(p);
    int slot = -1;
    int spare = -1;
    for (int i = 0; i < 64; i++)
    {
        if (sPuffs[i].mpSprite == p)
        {
            slot = i;
            break;
        }
        if (spare < 0 && (sPuffs[i].mpSprite == nullptr || nowMs - sPuffs[i].mSeenMs > 150))
        {
            spare = i;
        }
    }
    if (slot < 0)
    {
        slot = spare >= 0 ? spare : (static_cast<int>(nowMs) & 63);
        sPuffs[slot].mpSprite = p;
        sPuffs[slot].mBaseZ = z;
    }
    else if (nowMs - sPuffs[slot].mSeenMs > 150)
    {
        // The pool reused the sprite for a new puff: its own first height is the one to measure from.
        sPuffs[slot].mBaseZ = z;
    }
    else if (z < sPuffs[slot].mBaseZ)
    {
        sPuffs[slot].mBaseZ = z;
    }
    sPuffs[slot].mSeenMs = nowMs;
    const float baseZ = sPuffs[slot].mBaseZ;
    // The puff climbs kFpPoint04 a tick for some sixty ticks (about two and a half cells): 0 that it has just left
    // the cigarette, 1 the last of it.
    const float rise = z - baseZ;
    const float age = rise < 0.0f ? 0.0f : (rise > 2.4f ? 1.0f : rise / 2.4f);
    float size = 0.0f;
    float lift = 0.0f;
    q->mX = ToF(p->mXy.x);
    q->mY = ToF(p->mXy.y);
    q->mAngle = 0.0f;
    q->mColour[0] = 0.80f;
    q->mColour[1] = 0.80f;
    q->mColour[2] = 0.83f;
    q->mColour[3] = 0.0f;
    q->mTexture = 0; // smoke
    q->mAdditive = false;
    q->mFlat = false;
    q->mNoDepth = false;
    if (cigFrame == 3)
    {
        // The smoker's own hand: a small steady wisp at mouth height.
        size = 0.06f;
        lift = 0.30f;
        q->mColour[3] = 0.30f;
    }
    else
    {
        // The puff: starts at the hand, widens and thins out as it climbs a hand's height over his head.
        size = 0.075f + 0.115f * age;
        lift = 0.30f + 0.32f * age;
        q->mColour[3] = 0.40f * (1.0f - 0.78f * age);
    }
    q->mZ = baseZ + lift;
    q->mWidth = size;
    q->mHeight = size;
    return true;
}

// A sprite the game lays on the ground rather than standing up: the skid marks a wheel leaves, the oil a car's
// oil-stain weapon drops, its mines and the blood pools a body bleeds. All are ordinary objects, so the difference is
// their own identity — the skid, oil and mine models by object id and the pool by the sprite the particle manager
// gives it (mDef112BaseSpriteIdx + 191). Turn 646: the oil and the mine were missing here, so a dropped slick (a
// black blob) or a mine (a coin) stood up facing the camera instead of lying on the road.
bool IsGroundDecal(Sprite* pSprite)
{
    if (!pSprite)
    {
        return false;
    }
    if (pSprite->mSpriteTypeEnum == sprite_types_enum::code_obj2_8 && gObjectDefinitions)
    {
        // The blood pool: ParticleManager::SpawnBlood's particle (Particle_4C::UpdateStaticAnim_state_39) walks its
        // sprite through six frames as the pool spreads (191 to 196). All six lie on the floor — the first one alone
        // being the decal is what made a pool flicker between a flat stain and a standing billboard as it grew.
        const s32 frame = pSprite->mTypeSpriteIdx - gObjectDefinitions->mDef112BaseSpriteIdx;
        if (frame >= 191 && frame <= 196)
        {
            return true;
        }
    }
    Object* pObject = pSprite->AsObject2C();
    if (!pObject || !pObject->mDefinition)
    {
        return false;
    }
    switch (pObject->mDefinition->mObjectIdx)
    {
        case objects::small_brown_skid_116:
        case objects::small_grey_skid_117:
        case objects::small_red_skid_118:
        case objects::medium_brown_skid_119:
        case objects::medium_grey_skid_120:
        case objects::medium_red_skid_121:
        case objects::big_white_skid_124:
        case objects::medium_white_skid_125:
        case objects::small_white_skid_126:
        case objects::huge_red_skid_144:
        case objects::huge_white_skid_145:
        case objects::huge_brown_skid_146:
        case objects::huge_grey_skid_147:
        case objects::big_grey_skid_250:
            return true;
        // reG2-3D (turn 646): the oil-stain weapon's slick — the growing one (5 sprite frames) and the finished
        // puddle it turns into for good — lies on the road like a skid mark (thin: depth 0.25 cells, no shadow);
        // so does a mine (a disc of dots, 0.16 x 0.16 cells), which stood up as a coin facing the camera.
        case objects::animating_oil_8:
        case objects::oil_9:
        case objects::mine_10:
            return true;
        default:
            return false;
    }
}

// The car's own doors: the game keeps each door's state and animation frame (Car_Door::mState, mAnimationFrame,
// animated when a pedestrian gets in or out), so a door is drawn open exactly while the game has it open. Read only.
// The swing is smoothed two ways (turn 447): opening, the game holds every animation frame for three ticks
// (Car_Door::mFrameDelay runs 2, 1, 0 before the frame advances), so the sub-frame progress is read off the delay
// and the panel moves in twelfths of its arc instead of quarters; and each door's fraction is eased over the
// rendered frames from the frame the car was last drawn on, so the panel leaves its stop gently, follows the
// game's frames and still lands on the game's own open value. The slots are keyed by the game's Car and recycled
// oldest-first, like the tilt's.
struct CarDoorSlot
{
    const void* mKey;
    float mOpen[4];
    int mLastFrame;
};
CarDoorSlot sCarDoor[64];

static float CarDoorTarget(const Car_Door* pDoor)
{
    const int state = pDoor->mState;
    if (state == car_door_state::open_1)
    {
        return 1.0f;
    }
    if (state == car_door_state::opening_2)
    {
        // AnimateOpening advances the frame when mFrameDelay reaches 0 and sets it back to 2: frame f is held at
        // delays 2, 1, 0, so the arc inside that frame is (2 - delay) / 3 of a frame.
        const int delay = pDoor->mFrameDelay < 0 ? 0 : (pDoor->mFrameDelay > 2 ? 2 : pDoor->mFrameDelay);
        const float open = (static_cast<float>(pDoor->mAnimationFrame) - 1.0f +
                            static_cast<float>(2 - delay) / 3.0f) / 4.0f;
        return open < 0.0f ? 0.0f : (open > 1.0f ? 1.0f : open);
    }
    if (state == car_door_state::closing_3)
    {
        // AnimateClosing drops one frame per tick: the panel is that many quarters of the arc out.
        const float frame = static_cast<float>(pDoor->mAnimationFrame) / 4.0f;
        return frame < 0.0f ? 0.0f : (frame > 1.0f ? 1.0f : frame);
    }
    if (state == car_door_state::about_to_close_4 || state == car_door_state::close_requested_5)
    {
        // The door is still open while the game waits out its two ticks before closing: the old reading fell
        // through to 0 here and the panel snapped shut two ticks before its own animation started.
        return 1.0f;
    }
    return 0.0f;
}

void ReadCarDoors(Car* pCar, float doors[4])
{
    float target[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    for (int d = 0; d < 4; d++)
    {
        const Car_Door* pDoor = pCar->GetDoor(static_cast<u8>(d));
        target[d] = pDoor ? CarDoorTarget(pDoor) : 0.0f;
    }
    CarDoorSlot* pSlot = nullptr;
    int freeSlot = -1;
    for (int i = 0; i < 64; i++)
    {
        if (sCarDoor[i].mKey == pCar)
        {
            pSlot = &sCarDoor[i];
            break;
        }
        if (freeSlot < 0 && (sCarDoor[i].mKey == nullptr || sFrameCounter - sCarDoor[i].mLastFrame > 120))
        {
            freeSlot = i;
        }
    }
    if (!pSlot)
    {
        pSlot = &sCarDoor[freeSlot >= 0 ? freeSlot : (sFrameCounter % 64)];
        pSlot->mKey = pCar;
        for (int d = 0; d < 4; d++)
        {
            pSlot->mOpen[d] = target[d];
        }
        pSlot->mLastFrame = sFrameCounter;
    }
    else if (pSlot->mLastFrame != sFrameCounter)
    {
        // The swing is eased over the rendered frames: 60 ms is fast enough that the door still trails the game's
        // own frames by well under one of them at walking pace, slow enough that a frame step changes the panel's
        // speed and not its position. A car that was not drawn for a few frames catches up in one go. The 3D view
        // and the top-down shadow pass both read the doors of a car in the same frame: only the first eases.
        int frames = sFrameCounter - pSlot->mLastFrame;
        if (frames < 1 || frames > 8)
        {
            frames = 1;
        }
        const float k = 1.0f - expf(-sWalkDt * static_cast<float>(frames) / 0.06f);
        for (int d = 0; d < 4; d++)
        {
            pSlot->mOpen[d] += (target[d] - pSlot->mOpen[d]) * k;
        }
        pSlot->mLastFrame = sFrameCounter;
    }
    for (int d = 0; d < 4; d++)
    {
        const float open = pSlot->mOpen[d];
        doors[d] = open < 0.0f ? 0.0f : (open > 1.0f ? 1.0f : open);
    }
}

// The footprint of the car sprite in cells, from the game's own car table (car_info.w/h / 64).
void ReadCarPlan(const Car* pCar, float* pWidth, float* pLength)
{
    *pWidth = 0.0f;
    *pLength = 0.0f;
    if (const car_info* pCarInfo =
            gGtx_0x106C ? gGtx_0x106C->get_car_info_4BF1F0(static_cast<u8>(pCar->mCarInfoIdx)) : nullptr)
    {
        *pWidth = static_cast<float>(pCarInfo->w) / 64.0f;
        *pLength = static_cast<float>(pCarInfo->h) / 64.0f;
    }
}

// Turn 540: the top of a model's bounding box in model space — the roof of a car or the top of a body's head —
// times `scale`. `fallback` is used when the model has no readable extents. The top-down 3D view lifts a card's
// shadow lookups to this height so the shadow-only model under it does not shade its own sprite.
float ModelTopHeight(int model, float scale, float fallback)
{
    float top = 0.0f;
    if (const PortModels3D::Model* pModel = PortModels3D::Get(model))
    {
        for (size_t m = 0; m < pModel->mMeshes.size(); m++)
        {
            if (pModel->mMeshes[m].mMax[1] > top)
            {
                top = pModel->mMeshes[m].mMax[1];
            }
        }
    }
    if (top <= 0.01f)
    {
        top = fallback;
    }
    return top * scale;
}

// Turn 625: the top of the player's car at the bonnet point — the model's centre line at kBonnetForward cells ahead
// of the middle (the model's front is -z, y is up). The bonnet view sits this high plus kBonnetLift, so its eye is
// just over the bonnet (or, on a cab-over van or truck, the front of its body). Measured once per model from the
// model's triangles: the highest triangle covering the centre line at that point, taking the top over a short stretch
// of the bonnet around it.
float BonnetTopHeight(int model)
{
    static std::map<int, float> sCache;
    std::map<int, float>::const_iterator it = sCache.find(model);
    if (it != sCache.end())
    {
        return it->second;
    }
    float top = 0.0f;
    if (const PortModels3D::Model* pModel = PortModels3D::Get(model))
    {
        for (size_t m = 0; m < pModel->mMeshes.size(); m++)
        {
            const PortModels3D::Mesh& mesh = pModel->mMeshes[m];
            const size_t count = mesh.mPos.size() / 3;
            for (size_t i = 0; i + 2 < mesh.mIdx.size(); i += 3)
            {
                const size_t ia = mesh.mIdx[i], ib = mesh.mIdx[i + 1], ic = mesh.mIdx[i + 2];
                if (ia >= count || ib >= count || ic >= count)
                {
                    continue;
                }
                const float x0 = mesh.mPos[ia * 3], y0 = mesh.mPos[ia * 3 + 1], z0 = mesh.mPos[ia * 3 + 2];
                const float x1 = mesh.mPos[ib * 3], y1 = mesh.mPos[ib * 3 + 1], z1 = mesh.mPos[ib * 3 + 2];
                const float x2 = mesh.mPos[ic * 3], y2 = mesh.mPos[ic * 3 + 1], z2 = mesh.mPos[ic * 3 + 2];
                if ((x0 > 0.0f && x1 > 0.0f && x2 > 0.0f) || (x0 < 0.0f && x1 < 0.0f && x2 < 0.0f))
                {
                    continue;
                }
                // The triangle's z span must cover the stretch of the centre line looked at.
                if (z0 < -(kBonnetForward + 0.04f) && z1 < -(kBonnetForward + 0.04f) &&
                    z2 < -(kBonnetForward + 0.04f))
                {
                    continue;
                }
                if (z0 > -(kBonnetForward - 0.04f) && z1 > -(kBonnetForward - 0.04f) &&
                    z2 > -(kBonnetForward - 0.04f))
                {
                    continue;
                }
                const float det = (z1 - z2) * (x0 - x2) + (x2 - x1) * (z0 - z2);
                if (fabsf(det) < 1e-9f)
                {
                    continue;
                }
                for (float f = kBonnetForward - 0.04f; f <= kBonnetForward + 0.04f; f += 0.02f)
                {
                    const float px = 0.0f, pz = -f;
                    const float l0 = ((z1 - z2) * (px - x2) + (x2 - x1) * (pz - z2)) / det;
                    const float l1 = ((z2 - z0) * (px - x2) + (x0 - x2) * (pz - z2)) / det;
                    const float l2 = 1.0f - l0 - l1;
                    if (l0 >= -0.001f && l1 >= -0.001f && l2 >= -0.001f)
                    {
                        const float y = l0 * y0 + l1 * y1 + l2 * y2;
                        if (y > top)
                        {
                            top = y;
                        }
                    }
                }
            }
        }
    }
    sCache[model] = top;
    return top;
}

// REG2_3D_DUPDBG=1: one line the first time a sprite is reported as a duplicate — HideSprite called twice for the
// same sprite in one frame, a car sprite drawn as an object-pool billboard — plus the model-fade lines in
// models3d_draw.cpp (UpdateModelFades: a model the game stopped handing in, one that came back after a gap).
// Turn 615: a car that the game's 2D view box dropped from view a few cells from the camera left a fading 3D ghost
// copy behind it, which on a ramp read as a car doubling and rising; ViewBoundsExtra widens that box in the 3D view.
static bool sDupDbg = getenv("REG2_3D_DUPDBG") != nullptr;

static bool DupLogFirstTime(const void* p)
{
    static const void* sLogged[256];
    static int sCount;
    for (int i = 0; i < sCount; i++)
    {
        if (sLogged[i] == p)
        {
            return false;
        }
    }
    if (sCount < 256)
    {
        sLogged[sCount++] = p;
        return true;
    }
    return false;
}

bool HideSprite(void* pSprite)
{
    const bool tpp = PollToggle();
    if (!tpp && !sTopDown3D)
    {
        // Turn 626: the game's particle sprites (explosion fireball and flash, the water cannon, the muzzle flash,
        // cigarette smoke) are replaced in the classic top-down frame by the same shared effect quads the 3D views
        // draw (PortParticles: the quad is queued for its height's layer, MapRenderer::Draw's PortParticles::
        // Draw2DLayer(2D)), so the two pictures come from one description. REG2_3D_PARTICLES=0 keeps the sprite art.
        if (PortParticles::Enabled())
        {
            PortParticles::Quad q;
            Sprite* pPart = static_cast<Sprite*>(pSprite);
            if (pPart && pPart->mpVisualShape && (CigaretteQuadForSprite(pPart, &q) || ParticleQuadForSprite(pPart, &q)))
            {
                if (q.mColour[3] > 0.004f)
                {
                    PortParticles::Emit(q);
                }
                return true;
            }
        }
        // Top-down: the game's sprites are the picture. The ones that cast a shadow in its own layer are recorded
        // for the sun's shadow map (PortTdSprites), so buildings are not the only casters there. (Turn 486: the
        // classic 2D frame — REG2_3D_TD2D=1 now that the top-down view is drawn by the 3D pipeline.)
        PortTdSprites::SetCarSpriteShadowLift(0.0f);
        if (PortTdSprites::Capturing() && gGame_0x40 && gGame_0x40->mDrawPlayer && gTextureCache_15D8)
        {
            Sprite* p = static_cast<Sprite*>(pSprite);
            if (p && p->mpVisualShape && p->CastsShadow())
            {
                // A car's sprite is the car seen from above; stood on edge as a card and thrown at the sun it makes
                // a stacked, jagged slab (the shadow the game's own top-down layer never had). Its 3D model is in the
                // addons for every car in the table, so the top-down map casts the car's real silhouette instead.
                if (Car* pCar = p->AsCar())
                {
                    const int model = PortModels3D::FindCar(pCar->mCarInfoIdx);
                    if (model >= 0 && !PortModels3DDraw::SpritesInsteadOfModels())
                    {
                        PortModels3DDraw::CarShadow caster = {};
                        caster.mModel = model;
                        caster.mX = ToF(p->mXy.x);
                        caster.mY = ToF(p->mXy.y);
                        caster.mZ = SpriteZ(p);
                        caster.mScale = kCarScale;
                        caster.mAngle = ToF(p->mRotation.rValue) * kAng16ToRadians;
                        ReadCarPlan(pCar, &caster.mPlanWidth, &caster.mPlanHeight);
                        float damage = static_cast<float>(pCar->mDamage) / 16000.0f;
                        caster.mDamage = damage < 0.0f ? 0.0f : (damage > 1.0f ? 1.0f : damage);
                        caster.mDamageBits = pCar->mDamagedAreas.GetRaw();
                        ReadCarDoors(pCar, caster.mDoors);
                        PortModels3DDraw::CaptureCarShadow(caster);
                        // The car's own model is in the shadow map right above its sprite: shade the sprite's sun
                        // term as if the query were at the roof, so the body is not shadowed by itself. The shadow
                        // the model casts still falls on the road around the car.
                        float modelTop = 0.0f;
                        if (const PortModels3D::Model* pModel = PortModels3D::Get(model))
                        {
                            for (size_t m = 0; m < pModel->mMeshes.size(); m++)
                            {
                                if (pModel->mMeshes[m].mMax[1] > modelTop)
                                {
                                    modelTop = pModel->mMeshes[m].mMax[1];
                                }
                            }
                        }
                        if (modelTop <= 0.01f)
                        {
                            modelTop = 0.50f;
                        }
                        PortTdSprites::SetCarSpriteShadowLift(modelTop * kCarScale + 0.08f);
                        return false;
                    }
                }
                // A pedestrian's 3D model casts the shadow too: the sprite card was the art of the current walk
                // frame stood on edge, so the shadow jumped with the animation and swung round the body as it
                // turned. The model follows the same gait the 3D view gives it (and lies down with the body).
                if (Char* pChar = p->AsCharB4())
                {
                    Ped* pPed = pChar->get_ped();
                    const int model = pPed ? PortModels3D::FindPedByOrdinal(pPed->mGraphicType) : -1;
                    if (pPed && model >= 0 && !PortModels3DDraw::SpritesInsteadOfModels())
                    {
                        PedLook look;
                        ReadPedLook(p, &look);
                        PortModels3DDraw::PedShadow caster = {};
                        caster.mModel = model;
                        caster.mX = ToF(p->mXy.x);
                        caster.mY = ToF(p->mXy.y);
                        caster.mZ = SpriteZ(p);
                        caster.mScale = look.mScale;
                        caster.mAngle = ToF(p->mRotation.rValue) * kAng16ToRadians;
                        memcpy(caster.mColours, look.mColours, sizeof(caster.mColours));
                        caster.mOutfit = look.mOutfit;
                        if (PedIsDown(pChar))
                        {
                            caster.mDown = true;
                            caster.mFall = 1.0f;
                            caster.mFallDir = 0;
                            caster.mFallPose = 0;
                        }
                        else
                        {
                            float speed = 0.0f;
                            PedGait(p, caster.mX, caster.mY, sWalkDt, &caster.mPhase, &caster.mSwing, &caster.mRun,
                                    &speed, pChar->mAnimationState);
                        }
                        PortModels3DDraw::CapturePedShadow(caster);
                        return false;
                    }
                }
                const STexture* pTexture = gTextureCache_15D8->GetSpriteTexture(p->mSpriteTypeEnum, p->mTypeSpriteIdx,
                                                                               p->mPaletteType, p->mRemap);
                if (pTexture)
                {
                    // The layer the game draws the sprite at (RoundZToLayer in Sprite::Draw).
                    const float z = floorf(ToF(p->mZpos) + 0.5f);
                    // Any remaining sprite card faces the light: a top-down sprite stood on edge as an oriented
                    // panel swung round with its rotation, so the shadow shrank and jumped as it turned.
                    PortTdSprites::Capture(const_cast<STexture*>(pTexture), ToF(p->mXy.x), ToF(p->mXy.y), z,
                                           ToF(p->mRotation.rValue) * kAng16ToRadians, ToF(p->mpVisualShape->mWidth),
                                           ToF(p->mpVisualShape->mHeight),
                                           p->mSpriteTypeEnum == sprite_types_enum::ped_3);
                }
            }
        }
        return false;
    }
    if (!gGame_0x40 || !gGame_0x40->mDrawPlayer)
    {
        return false;
    }
    // A sprite may only go away when the 3D view is really there to replace it: a baked world, a target and a way to
    // draw something in its place. Otherwise the 2D layer would vanish under a 3D frame.
    if (!sWorldBaked || !PortWorld3D::HasGeometry() || !PortPass3D::Ready())
    {
        return false;
    }
    const bool haveModels = PortModels3DDraw::Ready();
    if (!haveModels && !PortModels3DDraw::SpritesReady())
    {
        return false;
    }

    Sprite* p = static_cast<Sprite*>(pSprite);
    if (sDupDbg && DupLogFirstTime(p))
    {
        for (size_t i = 0; i < sSpritesSeen.size(); i++)
        {
            if (sSpritesSeen[i] == p)
            {
                // The same sprite walked into the draw list twice in one frame (it sits in two cells' buckets, or
                // the game added two links): in 2D that is the same picture twice, in 3D a second model or card.
                LogLine("[dupdbg] sprite %p type %d drawn again this frame at %.2f %.2f z %.2f\n",
                        static_cast<void*>(p), static_cast<int>(p->mSpriteTypeEnum), ToF(p->mXy.x), ToF(p->mXy.y),
                        SpriteZ(p));
                break;
            }
        }
    }
    sSpritesSeen.push_back(p);
    const STexture* pSpriteTexture =
        gTextureCache_15D8
            ? gTextureCache_15D8->GetSpriteTexture(p->mSpriteTypeEnum, p->mTypeSpriteIdx, p->mPaletteType, p->mRemap)
            : nullptr;

    // The turret objects the game attaches to a tank, a fire truck or the gun jeep (its own cannon sprites): the car's
    // model now carries that assembly as geometry the renderer turns by the game's angle, so the attached sprite
    // would be a second cannon floating over the roof. Hidden wherever the owning car has a 3D model to stand in.
    if (Object* pAttached = p->AsObject2C())
    {
        const s32 attachedModel = pAttached->mDefinition ? pAttached->mDefinition->mObjectIdx : -1;
        if (attachedModel == objects::water_cannon_114 || attachedModel == objects::tank_cannon_148 || attachedModel == 248)
        {
            Car* pOwner = nullptr;
            if (gCar_BC_Pool)
            {
                for (Car* pCandidate = gCar_BC_Pool->GetFirstCar_420E50(); pCandidate && !pOwner;
                     pCandidate = pCandidate->mpNext)
                {
                    if (!pCandidate->mCarSprite)
                    {
                        continue;
                    }
                    for (AttachedSprite* a = pCandidate->mAttachments.mP18; a; a = a->mpNext)
                    {
                        if (a->mpSprite == p)
                        {
                            pOwner = pCandidate;
                            break;
                        }
                    }
                }
            }
            if (pOwner && !sTopDown3D && PortModels3D::FindCar(pOwner->mCarInfoIdx) >= 0)
            {
                sSpritesHidden++;
                return true;
            }
        }
    }

    // The game's own sprite as a billboard: the test build uses it for everything, and it is the fallback for a body
    // or a vehicle whose model is missing. An object — a lamp post, a pick-up, a decoration — always takes this road:
    // there are no models for those, and drawing them keeps the street furnished.
    // Turn 540: how far the card's shadow lookups are lifted — set below for a card lying under its own shadow-only
    // model. The card is added before the model, so the lift is applied here as the billboard is placed.
    float shadowLift = 0.0f;
    auto addBillboard = [&](float fade = 1.0f, bool castsShadow = true) -> bool {
        if (!pSpriteTexture || !p->mpVisualShape)
        {
            return false;
        }
        // Turn 633: a car's card is the picture Sprite::Draw would have drawn — the game's damage / door-delta mask
        // texture, and at dusk/night the lights-only overlay quad — not the base sprite.
        const void* pBodyKey = pSpriteTexture;
        const void* pLightsKey = nullptr;
        if (p->AsCar())
        {
            CarCardTextures(p, pSpriteTexture, &pBodyKey, &pLightsKey);
        }
        const float cardX = ToF(p->mXy.x);
        const float cardY = ToF(p->mXy.y);
        const float cardZ = SpriteZ(p);
        const float cardW = ToF(p->mpVisualShape->mWidth);
        const float cardH = ToF(p->mpVisualShape->mHeight);
        const float cardAngle = ToF(p->mRotation.rValue) * kAng16ToRadians;
        // Turn 633: the classic 2D renderer draws a sprite after the map blocks of its own layer and before the layer
        // above (Sprite::ComputeZLayer); the top-down card is depth-tested at that layer's top plane so the ramp
        // under it cannot clip it, while a deck or wall of a higher layer still covers it.
        const float layerZ = sTopDown3D ? static_cast<float>(p->ComputeZLayer()) + 1.0f + 0.02f : 0.0f;
        PortModels3DDraw::AddSprite(pBodyKey, cardX, cardY, cardZ, cardW, cardH, cardAngle,
                                    castsShadow && p->CastsShadow());
        PortModels3DDraw::SetLastFade(fade);
        if (shadowLift > 0.0f)
        {
            PortModels3DDraw::SetLastSunLift(shadowLift);
        }
        if (layerZ > 0.0f)
        {
            PortModels3DDraw::SetLastDepthZ(layerZ);
        }
        sInstances++;
        if (pLightsKey)
        {
            PortModels3DDraw::AddSprite(pLightsKey, cardX, cardY, cardZ, cardW, cardH, cardAngle, false);
            PortModels3DDraw::SetLastFade(fade);
            PortModels3DDraw::SetLastUnlitCard(true);
            if (layerZ > 0.0f)
            {
                PortModels3DDraw::SetLastDepthZ(layerZ);
            }
            sInstances++;
        }
        return true;
    };
    // Turn 510: in the top-down 3D view the colour picture is the game's sprites (the billboard), but a car or a
    // body with a 3D model casts that model's shadow into the sun and lamp maps, exactly as the 3D view does. A
    // sprite card lying in the top-down camera's plane and lifted half its height over the road threw its picture
    // at the sun away from the car (and before the shader fix, unrotated); the model stands on the road and casts
    // the real silhouette. The car / body branches below add it, marked shadow-only so the colour pass skips it.
    bool shadowModel = false;
    if (sTopDown3D && haveModels && !sSpritesForced && pSpriteTexture && p->mpVisualShape)
    {
        if (Car* pShadowCar = p->AsCar())
        {
            const int model = PortModels3D::FindCar(pShadowCar->mCarInfoIdx);
            shadowModel = model >= 0;
            if (shadowModel)
            {
                // Turn 540: the card queries the shadow maps at the model's roof (the classic top-down view's own
                // lift, PortTdSprites::SetCarSpriteShadowLift), so the model above it does not shade the sprite.
                shadowLift = ModelTopHeight(model, kCarScale, 0.50f) + 0.08f;
            }
        }
        else if (Char* pShadowChar = p->AsCharB4())
        {
            Ped* pShadowPed = pShadowChar->get_ped();
            const int model = pShadowPed ? PortModels3D::FindPedByOrdinal(pShadowPed->mGraphicType) : -1;
            shadowModel = model >= 0;
            if (shadowModel)
            {
                PedLook look = {};
                ReadPedLook(p, &look);
                shadowLift = ModelTopHeight(model, look.mScale, 0.50f) + 0.08f;
            }
        }
    }
    // The view change's staggered sprite -> model change: the card's own alpha fades out first (spriteFade, 1 full ..
    // 0 gone) and the model fades in after a short gap (modelBlend, 0 gone .. 1 full) — ViewTransitionSpriteFade /
    // ViewTransitionModelBlend, and REG2_3D_MODELBLEND still cross-fades both at one value for a still. A body
    // without sprite art of its own has no card to fade from, so its model stays fully there. In the top-down 3D
    // view the sprite is the picture and the model is only its shadow caster: no fade, the card stays at full
    // strength and the model is not faded.
    const float modelBlend =
        shadowModel ? 1.0f : ((pSpriteTexture && p->mpVisualShape) ? ViewTransitionModelBlend() : 1.0f);
    const float spriteFade =
        shadowModel ? 1.0f : ((pSpriteTexture && p->mpVisualShape) ? ViewTransitionSpriteFade() : 0.0f);

    // Flamethrower stream particles: additive, unlit, wider than the top-down silhouette so the moving frames
    // overlap along the jet. The game's particle positions, frames and count stay the source of truth; only the
    // presentation changes (the same sprite art, drawn the way a stream reads in 3D).
    if (IsFlameStreamSprite(p) && pSpriteTexture && p->mpVisualShape)
    {
        const float h = ToF(p->mpVisualShape->mHeight);
        const float w = h * 0.45f;
        PortModels3DDraw::AddFlame(pSpriteTexture, ToF(p->mXy.x), ToF(p->mXy.y), SpriteZ(p), w, h * 0.62f,
                                   ToF(p->mRotation.rValue) * kAng16ToRadians);
        sInstances++;
        sSpritesHidden++;
        return true;
    }
    // Cigarette smoke and the game's particle sprites (fire, explosions, the water cannon, the muzzle flash) are
    // tiny placeholder frames: the port draws its own effect quads in their place, from the one description both
    // views use (ParticleQuadForSprite / CigaretteQuadForSprite, PortParticles, turn 626).
    {
        PortParticles::Quad q;
        if (CigaretteQuadForSprite(p, &q))
        {
            if (q.mColour[3] > 0.004f)
            {
                PortParticles::Emit(q);
                sInstances++;
            }
            sSpritesHidden++;
            return true;
        }
        if (ParticleQuadForSprite(p, &q))
        {
            PortParticles::Emit(q);
            sInstances++;
            sSpritesHidden++;
            return true;
        }
    }
    if (PortModels3DDraw::SpritesInsteadOfModels() || !haveModels)
    {
        // Turn 510: the sprite card is the picture; a car or a body with a 3D model is also added as a shadow-only
        // caster by its own branch below, so its billboard does not throw a card shadow of its own.
        const bool drawn = addBillboard(1.0f, !shadowModel);
        if (!shadowModel)
        {
            sSpritesHidden++;
            return drawn || !pSpriteTexture;
        }
    }
    if (Car* pCar = p->AsCar())
    {
        const int model = PortModels3D::FindCar(pCar->mCarInfoIdx);
        if (model >= 0)
        {
            // The top-down end of the view change: the car is still its game sprite, exactly as the 2D view draws it
            // (fading out over the first step of the swoop, ViewTransitionSpriteFade).
            if (modelBlend <= 0.001f && addBillboard(spriteFade))
            {
                sSpritesHidden++;
                return true;
            }
            float colours[9][3];
            ReadCarLook(pSpriteTexture, colours);
            // The car's own damage, the number the top-down view picks its sprite with: 0 clean, 32001 a wreck.
            // Read, never written — the model shows what the game's car has taken, the game keeps its own state.
            float damage = static_cast<float>(pCar->mDamage) / 16000.0f;
            damage = damage < 0.0f ? 0.0f : (damage > 1.0f ? 1.0f : damage);
            // The footprint of the car sprite, in cells, from the game's own car table: the renderer projects the
            // sprite onto the model from this and the sprite texture's own bounds, so no sprite layout is stored in
            // the model file.
            float planWidth = 0.0f, planLength = 0.0f;
            ReadCarPlan(pCar, &planWidth, &planLength);
            float doors[4];
            ReadCarDoors(pCar, doors);
            // The roof turret's own turn: the game keeps the angle on the attached cannon sprite (the tank's cannon,
            // the fire truck's water cannon, the gun jeep's machine gun), relative to the car's own facing — the
            // same number the top-down view draws the attached sprite at (Sprite rotation + mOffsetRot).
            float turret = 0.0f;
            if (pCar->IsTank() || pCar->IsFireTruck() || pCar->IsGunJeep())
            {
                for (AttachedSprite* a = pCar->mAttachments.mP18; a; a = a->mpNext)
                {
                    Object* pAttached = a->mpSprite ? a->mpSprite->AsObject2C() : nullptr;
                    if (!pAttached || !pAttached->mDefinition)
                    {
                        continue;
                    }
                    const s32 attachedModel = pAttached->mDefinition->mObjectIdx;
                    if (attachedModel == objects::water_cannon_114 || attachedModel == objects::tank_cannon_148 ||
                        attachedModel == 248)
                    {
                        turret = ToF(a->mOffsetRot.rValue) * kAng16ToRadians;
                        break;
                    }
                }
            }
            // The car's own lit lamps, from the same delta bits the game draws its sprite with: headlights
            // (FrontRightHeadlight_6 / FrontLeftHeadlight_23) and brake lights (BackRightBrakeLight_5 /
            // BackLeftBrakeLight_22). Damage clears the bit the lamp is on, so a smashed lamp stays dark.
            const unsigned int lampBits = pCar->mDamagedAreas.GetRaw();
            const float lampFront = (lampBits & ((1u << 6) | (1u << 23))) != 0u ? 1.0f : 0.0f;
            const float lampRear = (lampBits & ((1u << 5) | (1u << 22))) != 0u ? 1.0f : 0.0f;
            // A wreck: the game's own `IsMaxDamage()` (mDamage at 32001) — the burnt-out body sits on its springs.
            const float wreck = pCar->IsMaxDamage() ? 1.0f : 0.0f;
            if (getenv("REG2_3D_CARDBG") && (pCar->mDamagedAreas.GetRaw() != 0u || pCar->mDamage > 0))
            {
                // What the model is given for one car: the damage number and the corner flags, so a car that was
                // hit in the game can be checked against the dent it shows.
                static unsigned sLastLog[16];
                static int sCarDbgCount;
                const unsigned slot = pCar->mCarInfoIdx & 15u;
                if ((sCarDbgCount++ % 240) == 0 || sLastLog[slot] != (pCar->mDamagedAreas.GetRaw() ^
                                                                     (static_cast<unsigned>(pCar->mDamage) << 8)))
                {
                    sLastLog[slot] = pCar->mDamagedAreas.GetRaw() ^ (static_cast<unsigned>(pCar->mDamage) << 8);
                    LogLine("[cardbg] car %d damage %d bits 0x%08x dent %.2f\n", static_cast<int>(pCar->mCarInfoIdx),
                            static_cast<int>(pCar->mDamage), pCar->mDamagedAreas.GetRaw(), damage);
                }
            }
            PortModels3DDraw::AddCar(model, ToF(p->mXy.x), ToF(p->mXy.y), SpriteZ(p), kCarScale,
                                     ToF(p->mRotation.rValue) * kAng16ToRadians, colours, pSpriteTexture, damage,
                                     pCar->mDamagedAreas.GetRaw(), planWidth, planLength, doors,
                                     pCar->AreEmergencyLightsOn(), turret, lampFront, lampRear, wreck);
            PortModels3DDraw::SetLastFadeKey(p);
            // The body leans with the ramp under it: the game keeps a car's z on the ramp's height field but the
            // sprite it draws is a picture from above with no attitude, so the 3D car drove up a ramp level on its
            // bumper. See CarSlopeTilt for the sampling and the easing.
            if (planWidth > 0.0f && planLength > 0.0f)
            {
                float tiltPitch = 0.0f, tiltRoll = 0.0f;
                CarSlopeTilt(p, ToF(p->mXy.x), ToF(p->mXy.y), SpriteZ(p), ToF(p->mRotation.rValue) * kAng16ToRadians,
                             planLength * kCarScale * 0.5f, planWidth * kCarScale * 0.5f, &tiltPitch, &tiltRoll);
                PortModels3DDraw::AddCarTilt(tiltPitch, tiltRoll);
            }
            if (shadowModel)
            {
                // The top-down 3D view's car: the sprite is the picture, this model only casts its shadow.
                PortModels3DDraw::SetLastShadowOnly(true);
            }
            if (modelBlend < 0.999f)
            {
                // The model arrives at modelBlend after the sprite card has already faded out (spriteFade, 0 by now —
                // it is only non-zero together with modelBlend through the REG2_3D_MODELBLEND still override).
                PortModels3DDraw::SetLastFade(modelBlend);
                if (spriteFade > 0.001f)
                {
                    addBillboard(spriteFade);
                }
            }
            // The HUD preview above the radar must not show the car the player is sitting in: when the camera rests
            // on their own ride it would draw the very car they are driving as a "vehicle ahead" card.
            Ped* pPlayerPed = (gGame_0x40 && gGame_0x40->mDrawPlayer) ? gGame_0x40->mDrawPlayer->GetCameraModePed()
                                                                      : nullptr;
            if (!shadowModel && !(pPlayerPed && pPlayerPed->get_car() == pCar))
            {
                NoteTppCar(p, model, ToF(p->mXy.x), ToF(p->mXy.y), SpriteZ(p), ToF(p->mRotation.rValue) * kAng16ToRadians);
            }
            sInstances++;
            sSpritesHidden++;
            return true;
        }
        // A vehicle with no model: its sprite as a billboard, not a hole. Said once per model in the log, so a
        // missing file is a line in the log and not a sprite the player has to notice.
        static unsigned char sMissingLogged[256];
        const int missingId = static_cast<int>(pCar->mCarInfoIdx);
        if (missingId >= 0 && missingId < 256 && !sMissingLogged[missingId])
        {
            sMissingLogged[missingId] = 1;
            LogLine("[render3d] car model %d has no 3D model: its sprite stands in\n", missingId);
        }
        const bool drawn = addBillboard();
        sSpritesHidden++;
        return drawn;
    }
    if (Char* pChar = p->AsCharB4())
    {
        Ped* pPed = pChar->get_ped();
        if (pPed)
        {
            const int model = PortModels3D::FindPedByOrdinal(pPed->mGraphicType);
            if (model >= 0)
            {
                // The top-down end of the view change: the body is still its game sprite, as the 2D view draws it
                // (fading out over the first step of the swoop, ViewTransitionSpriteFade).
                if (modelBlend <= 0.001f && addBillboard(spriteFade))
                {
                    sSpritesHidden++;
                    return true;
                }
                // The body is sized and painted from the sprite it stands in for, so it keeps the sprite's
                // proportions against the map and wears the sprite's own colours.
                PedLook look;
                ReadPedLook(p, &look);
                const bool down = PedIsDown(pChar);
                // The collapse of a body that went down: the sprite that fell and how far through its fall it is.
                static const Sprite* sFallKey[64];
                static float sFallT[64];
                if (down)
                {
                    // Run over, shot or knocked off its feet: a body on the ground, not a man still standing at the
                    // spot where the game laid him down. The collapse is animated over a third of a second (the
                    // body tips over about its feet) instead of cutting from the standing pose to the lying one,
                    // so being hit reads as a fall.
                    int slot = -1;
                    int spare = -1;
                    for (int i = 0; i < 64; i++)
                    {
                        if (sFallKey[i] == p)
                        {
                            slot = i;
                            break;
                        }
                        if (!sFallKey[i] && spare < 0)
                        {
                            spare = i;
                        }
                    }
                    if (slot < 0)
                    {
                        slot = spare >= 0 ? spare : 0;
                        sFallKey[slot] = p;
                        sFallT[slot] = 0.0f;
                    }
                    sFallT[slot] += sWalkDt / 0.34f;
                    if (sFallT[slot] > 1.0f)
                    {
                        sFallT[slot] = 1.0f;
                    }
                    // Which way he went down and how he lies, read from the very sprite the top-down view would draw:
                    // the lying poses of the ped block are offsets 72 (on his back, arms up), 80 (on his face), 156
                    // and 157 (the two twisted ones, 156 face down and 157 on his back). While the game is still
                    // playing the knock-down or the fall it has no lying pose yet, so the state says which way the
                    // body goes: hit from the front throws it backwards, hit from behind pushes it onto its face.
                    int fallDir = 0;
                    int fallPose = 0;
                    const int blockBase = PedSpriteBlockBase(static_cast<int>(p->mTypeSpriteIdx));
                    const int ladder = static_cast<int>(p->mTypeSpriteIdx) - blockBase;
                    switch (ladder)
                    {
                        case 72:
                            fallDir = 1;
                            break;
                        case 80:
                            fallDir = 0;
                            break;
                        case 156:
                            fallDir = 0;
                            fallPose = 1;
                            break;
                        case 157:
                            fallDir = 1;
                            fallPose = 1;
                            break;
                        default:
                            switch (pChar->mAnimationState)
                            {
                                case Char_Anim_state::Knocked_Down_Hit_Front_15:
                                case Char_Anim_state::Electrocuted_17:
                                    fallDir = 1;
                                    break;
                                case Char_Anim_state::Knocked_Down_Hit_Behind_16:
                                case Char_Anim_state::Normal_Fall_11:
                                case Char_Anim_state::Lethal_Fall_12:
                                default:
                                    fallDir = 0;
                                    break;
                            }
                            break;
                    }
                    // The game's own frames drive the collapse where it has them: the knock-down runs eight frames
                    // (base + 65..72 / 73..80) and the fall seventeen (base + 81..97), so the body tips over in step
                    // with the sprite it stands in for instead of on a timer of the port's own.
                    float fall = sFallT[slot];
                    if (pChar->mAnimationState == Char_Anim_state::Knocked_Down_Hit_Front_15 ||
                        pChar->mAnimationState == Char_Anim_state::Knocked_Down_Hit_Behind_16)
                    {
                        const float f = (static_cast<float>(pChar->mAnimationFrame) + 1.0f) / 8.0f;
                        fall = f < 0.05f ? 0.05f : (f > 1.0f ? 1.0f : f);
                    }
                    else if (pChar->mAnimationState == Char_Anim_state::Normal_Fall_11 ||
                             pChar->mAnimationState == Char_Anim_state::Lethal_Fall_12)
                    {
                        const float f = (static_cast<float>(pChar->mAnimationFrame) + 1.0f) / 17.0f;
                        fall = f < 0.05f ? 0.05f : (f > 1.0f ? 1.0f : f);
                    }
                    else
                    {
                        fall = 1.0f;
                    }
                    // A charred corpse (Char_Anim_state::Charred_Corpse_21) is the blackened body the sprite draws
                    // burnt: the model's own colours go to soot, with just enough left to read as a body.
                    float charred[8][3];
                    if (pChar->mAnimationState == Char_Anim_state::Charred_Corpse_21)
                    {
                        for (int i = 0; i < 8; i++)
                        {
                            for (int c = 0; c < 3; c++)
                            {
                                charred[i][c] = look.mColours[i][c] * 0.16f + 0.015f;
                            }
                        }
                    }
                    PortModels3DDraw::AddPedLying(model, ToF(p->mXy.x), ToF(p->mXy.y), SpriteZ(p), look.mScale,
                                                  ToF(p->mRotation.rValue) * kAng16ToRadians,
                                                  pChar->mAnimationState == Char_Anim_state::Charred_Corpse_21
                                                      ? charred
                                                      : look.mColours,
                                                  fall, look.mOutfit, fallDir, fallPose);
                    // Turn 556: the player's own body does not dissolve (a warp of the player keeps him solid);
                    // every other body and car follows the spawn/despawn fade.
                    if (!(gGame_0x40->mDrawPlayer && pPed == gGame_0x40->mDrawPlayer->GetCameraModePed()))
                    {
                        PortModels3DDraw::SetLastFadeKey(p);
                    }
                }
                else
                {
                    // Back on his feet: forget the collapse so a second knock-down falls again instead of snapping.
                    for (int i = 0; i < 64; i++)
                    {
                        if (sFallKey[i] == p)
                        {
                            sFallKey[i] = nullptr;
                            sFallT[i] = 0.0f;
                        }
                    }
                    float phase = 0.0f, swing = 0.0f, run = 0.0f, speed = 0.0f;
                    PedGait(p, ToF(p->mXy.x), ToF(p->mXy.y), sWalkDt, &phase, &swing, &run, &speed,
                            pChar->mAnimationState);
                    // The stride comes from the distance the body covered and its length from the speed, so the cadence
                    // follows how fast he is actually going: a slow step takes longer than a fast one, and a body
                    // speeding up passes through the longer strides (and the bending arms and the lean) instead of
                    // cutting from the game's walk frames to its run frames at a threshold. A body standing in the
                    // walking state (against a wall, turning on the spot) therefore stays standing, which is right.
                    if (getenv("REG2_3D_GAITDBG"))
                    {
                        static int sStill, sMoving;
                        if (swing > 0.1f)
                        {
                            sMoving++;
                        }
                        else
                        {
                            sStill++;
                        }
                        if (((sMoving + sStill) % 40) == 0)
                        {
                            LogLine("[gait] drawn %d moving, %d standing; last at %.2f %.2f phase %.2f swing %.2f run "
                                    "%.2f speed %.2f cells/s dt %.3f\n",
                                    sMoving, sStill, ToF(p->mXy.x), ToF(p->mXy.y), phase, swing, run, speed, sWalkDt);
                            sMoving = sStill = 0;
                        }
                    }
                    // The player's own body: the same size as everyone else's (kPlayerScale is 1.0). It is never
                    // hidden: when the walls squeeze the boom the camera lifts over the shoulder instead (see
                    // BuildCamera), so the model stays in view as long as it is drawn by the game at all.
                    const bool isPlayer = gGame_0x40->mDrawPlayer &&
                                          pPed == gGame_0x40->mDrawPlayer->GetCameraModePed();
                    if (isPlayer && getenv("REG2_3D_TESTSMOKE") && pChar->mCharState != Char_B4_state::Smoking_35)
                    {
                        // Test switch: the player lights up again and again, so the idle smoking animation and its
                        // cigarette smoke can be looked at without waiting for the game's own random roll.
                        pChar->mCharState = Char_B4_state::Smoking_35;
                        pChar->mAnimationFrame = 0;
                    }
                    // A jump (Char::DoJump sets Char_B4_state::Jumping_15 and plays five frames of Jumping_5): the
                    // body in the air gets its own pose instead of the walk, and the game's own bonus jump over a
                    // vehicle — the one mJumpOverTimer opens when a pedestrian runs into a car — sweeps the legs to
                    // one side and puts a hand on the bonnet.
                    float jump = 0.0f;
                    bool vault = false;
                    if (pChar->GetCharState() == Char_B4_state::Jumping_15 ||
                        pChar->mAnimationState == Char_Anim_state::Jumping_5)
                    {
                        // The game's jump plays frames 0..8 (rising 1-4, the hang at 5, landing at 8): the pose
                        // runs over the whole cycle and is back to standing on the landing frame.
                        jump = (static_cast<float>(pChar->mAnimationFrame) + 1.0f) / 9.0f;
                        jump = jump < 0.08f ? 0.08f : (jump > 1.0f ? 1.0f : jump);
                        // The vault is the same Jumping_5 state while the body is over a vehicle: the game stops the
                        // jump's arc at its hang frame, keeps the body on the top layer over the car and flags the
                        // collision as a car one. (mJumpOverTimer is not used here: it also opens an ordinary jump
                        // when a run is blocked by a wall or a crate.)
                        vault = pChar->mCollidedEntityType == 1 || pChar->mForceTopLayer;
                    }
                    if (getenv("REG2_3D_PEDSYNC"))
                    {
                        // The 3D body stands where the game's own sprite stands and faces where it faces: the numbers
                        // logged here are the ones the sprite itself carries, the same the top-down view draws with.
                        LogLine("[pedsync] sprite %p at %.2f %.2f z %.2f, facing %.1f deg (%.2f %.2f) = the sprite's "
                                "own; 3D body scale %.2f gait phase %.2f swing %.2f jump %.2f vault %d\n",
                                (const void*)p, ToF(p->mXy.x), ToF(p->mXy.y), SpriteZ(p),
                                ToF(p->mRotation.rValue) * kAng16ToRadians * 57.2958f,
                                sinf(ToF(p->mRotation.rValue) * kAng16ToRadians),
                                cosf(ToF(p->mRotation.rValue) * kAng16ToRadians),
                                look.mScale * (isPlayer ? kPlayerScale : 1.0f), phase, swing, jump, vault ? 1 : 0);
                    }
                    // The clock a standing body breathes and shifts its weight on: the wall time (wrapped so the
                    // float keeps its resolution), offset per body so a queue at a bus stop is not breathing in
                    // unison. `now` is the same reading the recoil below decays on.
                    const Uint64 now = SDL_GetTicks();
                    const float idle = static_cast<float>(now % 600000) * 0.001f +
                                       static_cast<float>(reinterpret_cast<uintptr_t>(p) % 997) * 0.001f;
                    // The animation state kept per body from frame to frame: the shoot's recoil, and the aim, guard
                    // and punch a pose blends through. The game hands these over as steps (bAttacking is on or off,
                    // Punching_4 is eight still frames); the pose eases into them so the arms swing up to the aim
                    // and back instead of snapping there in one frame. Keyed by the game's own sprite, like the
                    // gait, and recycled oldest-first when a busy street outnumbers the table.
                    struct PedAnimState
                    {
                        const void* mpKey;
                        const Ped* mpPed;
                        int mLastReload;
                        float mRecoil;
                        float mAttack;
                        float mGuard;
                        float mPunch;
                        float mSmoke;
                        Uint64 mTicks;
                        int mLastFrame;
                    };
                    static PedAnimState sAnimStates[64];
                    PedAnimState* pAnim = nullptr;
                    int animFree = -1;
                    for (int i = 0; i < 64; i++)
                    {
                        if (sAnimStates[i].mpKey == p && p != nullptr)
                        {
                            pAnim = &sAnimStates[i];
                            break;
                        }
                        if (animFree < 0 && (sAnimStates[i].mpKey == nullptr ||
                                             sFrameCounter - sAnimStates[i].mLastFrame > 120))
                        {
                            animFree = i;
                        }
                    }
                    if (!pAnim)
                    {
                        pAnim = &sAnimStates[animFree >= 0 ? animFree : (sFrameCounter % 64)];
                        pAnim->mpKey = p;
                        pAnim->mpPed = pPed;
                        pAnim->mLastReload = -1;
                        pAnim->mRecoil = 0.0f;
                        pAnim->mAttack = 0.0f;
                        pAnim->mGuard = 0.0f;
                        pAnim->mPunch = 1.0f;
                        pAnim->mSmoke = 0.0f;
                        pAnim->mTicks = now;
                    }
                    pAnim->mLastFrame = sFrameCounter;
                    pAnim->mpPed = pPed;
                    // The frame time this body is animated over (a body that was just added has none yet).
                    float animDt = now > pAnim->mTicks ? static_cast<float>(now - pAnim->mTicks) / 1000.0f : 0.0f;
                    pAnim->mTicks = now;
                    if (animDt > 0.2f)
                    {
                        animDt = 0.2f;
                    }
                    // A gun in his hand: the arms carry it in front instead of swinging with the steps, and the
                    // attack flag raises it to the aim. The weapon is the game's own (`mSelectedWeapon`); a
                    // two-handed one — smg, silenced smg, shotgun, rocket launcher, flamethrower — brings the
                    // other hand across too; molotov and grenade are thrown (3); the paired pistols (4) put a
                    // pistol in each hand, so both arms take the one-handed gun's pose (the left mirrored).
                    float weapon = 0.0f;
                    float attack = 0.0f;
                    float recoil = 0.0f;
                    int weaponModel = -1;
                    if (pPed->mSelectedWeapon)
                    {
                        const int type = pPed->mSelectedWeapon->GetWeaponType();
                        const bool throwable = type == weapon_type::molotov || type == weapon_type::grenade;
                        const bool paired = type == weapon_type::dual_pistol;
                        const bool twoHanded = type == weapon_type::smg || type == weapon_type::silence_smg ||
                                               type == weapon_type::shotgun || type == weapon_type::rocket ||
                                               type == weapon_type::flamethrower;
                        weapon = throwable ? 3.0f : (paired ? 4.0f : (twoHanded ? 2.0f : 1.0f));
                        // The shape in the hand is the weapon's own: weapons/wpn_<type>.glb, one model per
                        // weapon_type (tools/models/blender/build_weapon.py) drawn from the game's own weapon
                        // icons — so the SMG is a machine pistol, the shotgun has its pump and stock, the rocket
                        // launcher is a tube with a scope and so on. A type with no hand shape (the car weapons)
                        // stays empty-handed.
                        weaponModel = type >= 0 && type <= weapon_type::dual_pistol ? type : 0;
                        attack = pPed->mBf21C.bAttacking ? 1.0f : 0.0f;
                        if (throwable && pPed->mPlayer && pPed->mPlayer->GetThrowCharge() > 0)
                        {
                            // The throw is being wound up: the arm goes back before the Punching_4 frames release it.
                            attack = 1.0f;
                        }
                        // The kick of a shot: the game's weapons count their reload down and jump back up the
                        // tick one fires, so an upward jump in mReloadTimer is a shot (the flamethrower and the
                        // shocker have no timer — they kick while the trigger is held). Purely visual, per body.
                        pAnim->mRecoil -= animDt * 6.5f;
                        if (pAnim->mRecoil < 0.0f)
                        {
                            pAnim->mRecoil = 0.0f;
                        }
                        const int reload = pPed->mSelectedWeapon->mReloadTimer;
                        if (!throwable && reload > pAnim->mLastReload && pAnim->mLastReload >= 0)
                        {
                            const bool rapid = type == weapon_type::smg || type == weapon_type::silence_smg ||
                                               type == weapon_type::flamethrower;
                            pAnim->mRecoil = rapid ? 0.45f : 1.0f;
                        }
                        else if (!throwable && attack > 0.5f && (type == weapon_type::flamethrower || type == weapon_type::shocker))
                        {
                            // A continuous stream: a small steady shake rather than one kick per shot.
                            const float phase = static_cast<float>(now) * 0.035f;
                            pAnim->mRecoil = 0.38f + 0.14f * sinf(phase);
                        }
                        pAnim->mLastReload = reload;
                        recoil = pAnim->mRecoil;
                    }
                    // The punch (and a thrown weapon's throw) is the game's own Punching_4 state, frames 0..7.
                    float punch = -1.0f;
                    if (pChar->mAnimationState == Char_Anim_state::Punching_4)
                    {
                        punch = (static_cast<float>(pChar->mAnimationFrame) + 0.5f) / 8.0f;
                        punch = punch > 1.0f ? 1.0f : punch;
                    }
                    // The pose eases into the aim and into the fight instead of taking the game's steps as they
                    // come: the aim flag is on or off, the guard goes up as the first punch frame starts and settles
                    // after the last one, and the punch itself is carried between the eight still frames. The
                    // weights are per second: the aim rises in about a tenth of a second, the guard a little
                    // slower, and the punch follows the frames closely (the frames step every 0.1 s).
                    const bool fighting = punch >= 0.0f;
                    const float aimRate = attack > pAnim->mAttack ? 14.0f : 8.0f;
                    const float guardRate = fighting ? 13.0f : 7.0f;
                    pAnim->mAttack += (attack - pAnim->mAttack) * Clamp01(animDt * aimRate);
                    pAnim->mGuard += ((fighting ? 1.0f : 0.0f) - pAnim->mGuard) * Clamp01(animDt * guardRate);
                    pAnim->mPunch += ((fighting ? punch : 1.0f) - pAnim->mPunch) * Clamp01(animDt * 16.0f);
                    const float aimEase = pAnim->mAttack;
                    const float guardEase = pAnim->mGuard;
                    const float punchEase = pAnim->mPunch;
                    // The haircut: the ped model carries nine styles (tools/blender/build_ped.py) and a body wears
                    // one of them for as long as he lives. Hashed from the sprite's own address, so it is random
                    // down a street and constant for one pedestrian, and it costs no game state (the game has no
                    // hairstyle of its own). REG2_3D_PLAYERHAIR=<0..8> picks the player's, since his own address
                    // would give him whichever style the allocator happened to produce.
                    const unsigned long long hash =
                        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p)) * 2654435761ull;
                    int hair = static_cast<int>(hash >> 17) % 9;
                    // The facial hair takes the same hash at another depth: five of every eight men are clean-shaven
                    // and the rest wear a moustache, a goatee or a full beard, so a street is not a queue of
                    // identical faces. REG2_3D_PLAYERBEARD=<0..3> picks the player's.
                    int beard = static_cast<int>((hash >> 29) % 8);
                    beard = beard >= 5 ? beard - 4 : 0;
                    // And the face shape: the jaw, the chin, the nose and the mouth differ in the three the model
                    // carries. REG2_3D_PLAYERFACE=<0..2> picks the player's.
                    int face = static_cast<int>((hash >> 21) % 3);
                    if (isPlayer)
                    {
                        if (const char* pPlayerHair = getenv("REG2_3D_PLAYERHAIR"))
                        {
                            hair = atoi(pPlayerHair);
                        }
                        else
                        {
                            hair = 0;
                        }
                        if (const char* pPlayerBeard = getenv("REG2_3D_PLAYERBEARD"))
                        {
                            beard = atoi(pPlayerBeard);
                        }
                        else
                        {
                            beard = 0;
                        }
                        if (const char* pPlayerFace = getenv("REG2_3D_PLAYERFACE"))
                        {
                            face = atoi(pPlayerFace);
                        }
                        else
                        {
                            face = 0;
                        }
                    }
                    // A cigarette in his hand: Char_B4_state::Smoking_35 plays the game's own eight frames of the
                    // stand-sit-smoke idle, and the hand comes up to the mouth over the first of them, stays for the
                    // drag (frame 5 is where the game lets the smoke out) and drops again. The frames hand the arm
                    // a triangle 0..1..0; the pose eases along it (a tenth of a second either way) so the hand
                    // comes up to the lips and down again instead of stepping through eight stills.
                    float smokeTarget = 0.0f;
                    if (pChar->mCharState == Char_B4_state::Smoking_35)
                    {
                        const int f = static_cast<int>(pChar->mAnimationFrame);
                        smokeTarget = f <= 1 ? 0.5f * static_cast<float>(f) : (f <= 5 ? 1.0f : 0.5f * (7 - f));
                    }
                    pAnim->mSmoke += (smokeTarget - pAnim->mSmoke) * Clamp01(animDt * 10.0f);
                    const float smoke = pAnim->mSmoke;
                    // The game's own car and current animations: the eight frames of a climb in, a climb out or a
                    // pull through the window, and the electrocuted body shaking on the spot. The pose the walk
                    // cannot carry is the renderer's (models3d_draw.cpp: CarPoseAnim); the frames are the game's.
                    int climb = 0;
                    float climbT = 0.0f, shock = 0.0f;
                    switch (pChar->mAnimationState)
                    {
                        case Char_Anim_state::Entering_Car_6:
                        case Char_Anim_state::Carjacking_9:
                            climb = 1;
                            climbT = (static_cast<float>(pChar->mAnimationFrame) + 0.5f) / 8.0f;
                            break;
                        case Char_Anim_state::Exiting_Car_7:
                            climb = 2;
                            climbT = (static_cast<float>(pChar->mAnimationFrame) + 0.5f) / 8.0f;
                            break;
                        case Char_Anim_state::Getting_pulled_out_of_car_8:
                            climb = 3;
                            climbT = (static_cast<float>(pChar->mAnimationFrame) + 0.5f) / 8.0f;
                            break;
                        case Char_Anim_state::Electrocuted_17:
                            shock = 1.0f;
                            // The shake's clock: a body held by the current stands where it is, so its stride phase is
                            // free to carry the jitter (the renderer reads it as seconds of shaking).
                            phase = static_cast<float>(SDL_GetTicks()) * 0.001f;
                            break;
                        default:
                            break;
                    }
                    PortModels3DDraw::AddPed(model, ToF(p->mXy.x), ToF(p->mXy.y), SpriteZ(p),
                                             look.mScale * (isPlayer ? kPlayerScale : 1.0f),
                                             ToF(p->mRotation.rValue) * kAng16ToRadians, look.mColours, phase,
                                             swing, jump, vault, weapon, aimEase, hair, beard, face, punchEase,
                                             recoil, look.mOutfit, smoke, run, weaponModel, climb, climbT, shock,
                                             idle, guardEase, p);
                    if (!isPlayer)
                    {
                        PortModels3DDraw::SetLastFadeKey(p);
                    }
                }
                if (shadowModel)
                {
                    // The top-down 3D view's body: the sprite is the picture, this model only casts its shadow.
                    PortModels3DDraw::SetLastShadowOnly(true);
                }
                if (modelBlend < 0.999f)
                {
                    // The model arrives at modelBlend after the sprite card has already faded out (spriteFade, 0 by
                    // now — it is only non-zero together with modelBlend through the REG2_3D_MODELBLEND override).
                    PortModels3DDraw::SetLastFade(modelBlend);
                    if (spriteFade > 0.001f)
                    {
                        addBillboard(spriteFade);
                    }
                }
                sInstances++;
                sSpritesHidden++;
                return true;
            }
        }
        // No model for this body: the game's own sprite stands in for it, and a body that has gone down is laid on the
        // ground with the sprite the game would have drawn, instead of a cut-out standing at its feet.
        const bool drawn = pChar && PedIsDown(pChar) && pSpriteTexture && p->mpVisualShape
                               ? (PortModels3DDraw::AddFlatSprite(
                                      pSpriteTexture, ToF(p->mXy.x), ToF(p->mXy.y), SpriteZ(p),
                                      ToF(p->mpVisualShape->mWidth), ToF(p->mpVisualShape->mHeight),
                                      ToF(p->mRotation.rValue) * kAng16ToRadians),
                                  1)
                               : addBillboard();
        sSpritesHidden++;
        return drawn;
    }
    // The gang car's logo: the game attaches a small icon object to the car's roof for its whole life. In the
    // top-down view it reads as a badge on the roof; stood up as a billboard here it hovered over the car. Draw it
    // as a flat decal on the model's roof instead, at the same size and angle the top-down view gives it.
    if (Object* pGang = p->AsObject2C())
    {
        if (pGang->IsGangIcon() && pSpriteTexture && p->mpVisualShape)
        {
            Car* pOwner = nullptr;
            if (gCar_BC_Pool)
            {
                for (Car* pCandidate = gCar_BC_Pool->GetFirstCar_420E50(); pCandidate && !pOwner;
                     pCandidate = pCandidate->mpNext)
                {
                    if (!pCandidate->mCarSprite)
                    {
                        continue;
                    }
                    for (AttachedSprite* a = pCandidate->mAttachments.mP18; a; a = a->mpNext)
                    {
                        if (a->mpSprite == p)
                        {
                            pOwner = pCandidate;
                            break;
                        }
                    }
                }
            }
            if (pOwner)
            {
                const int model = PortModels3D::FindCar(pOwner->mCarInfoIdx);
                if (model >= 0)
                {
                    float roofTop = 0.0f;
                    if (const PortModels3D::Model* pModel = PortModels3D::Get(model))
                    {
                        for (size_t m = 0; m < pModel->mMeshes.size(); m++)
                        {
                            if (pModel->mMeshes[m].mMax[1] > roofTop)
                            {
                                roofTop = pModel->mMeshes[m].mMax[1];
                            }
                        }
                    }
                    if (roofTop <= 0.01f)
                    {
                        roofTop = 0.46f;
                    }
                    float iconW = ToF(p->mpVisualShape->mWidth);
                    float iconH = ToF(p->mpVisualShape->mHeight);
                    float planWidth = 0.0f, planLength = 0.0f;
                    ReadCarPlan(pOwner, &planWidth, &planLength);
                    // The icon's sprite cell is bigger than the roof it sits on: cap the decal to the roof's own
                    // plan so the badge stays on the car instead of sticking out past its flanks.
                    if (planWidth > 0.05f && iconW > planWidth * 0.88f)
                    {
                        const float k = planWidth * 0.88f / iconW;
                        iconW *= k;
                        iconH *= k;
                    }
                    if (planLength > 0.05f && iconH > planLength * 0.42f)
                    {
                        const float k = planLength * 0.42f / iconH;
                        iconW *= k;
                        iconH *= k;
                    }
                    PortModels3DDraw::AddRoofSprite(pSpriteTexture, ToF(p->mXy.x), ToF(p->mXy.y),
                                                    SpriteZ(p) + roofTop * kCarScale + 0.012f, iconW, iconH,
                                                    ToF(p->mRotation.rValue) * kAng16ToRadians);
                    sInstances++;
                    sSpritesHidden++;
                    return true;
                }
            }
        }
    }
    // A decal on the ground: a skid mark, a blood pool, a foot print. It is the one kind of sprite that must not
    // face the camera — the game draws it flat in its top-down view, and standing it up made a tyre mark into a
    // billboard hovering in the middle of the street.
    if (IsGroundDecal(p) && pSpriteTexture && p->mpVisualShape)
    {
        // reG2-3D (docs-3d/PLAN-GTA2-RECOMPILED.md): GORE's BIGGER POOLS: a chosen pool's decal is 1.6 x as wide
        const float poolScale = PortGore::PoolDecalScale(p);
        PortModels3DDraw::AddFlatSprite(pSpriteTexture, ToF(p->mXy.x), ToF(p->mXy.y), SpriteZ(p),
                                        ToF(p->mpVisualShape->mWidth) * poolScale,
                                        ToF(p->mpVisualShape->mHeight) * poolScale,
                                        ToF(p->mRotation.rValue) * kAng16ToRadians);
        sInstances++;
        sSpritesHidden++;
        return true;
    }
    // REG2_3D_OBJDBG=1: every kind of object sprite this view is asked to stand up, once per (type, index), with the
    // size the game gives it. Which sprite a lamp post really is cannot be settled from the art dumped offline — the
    // atlases carry several runs under one name — but a lamp is one cell wide and three tall, and the sizes say it.
    {
        static const bool sObjDbg = getenv("REG2_3D_OBJDBG") != NULL;
        static unsigned int sSeen[512];
        static int sSeenCount;
        if (sObjDbg && p->mpVisualShape)
        {
            const unsigned int key = (static_cast<unsigned int>(p->mSpriteTypeEnum) << 24) |
                                     (static_cast<unsigned int>(p->mTypeSpriteIdx) << 8) |
                                     static_cast<unsigned int>(p->mPaletteType);
            bool known = false;
            for (int i = 0; i < sSeenCount; i++)
            {
                if (sSeen[i] == key)
                {
                    known = true;
                    break;
                }
            }
            if (!known && sSeenCount < 512)
            {
                sSeen[sSeenCount++] = key;
                // The object's own id is what a model would be chosen by: a bush is object 11 whichever sprite frame
                // the game happens to be showing this frame, and a sprite index alone does not say that.
                int objectIdx = -1;
                Object* pObject = p->AsObject2C();
                if (pObject && pObject->mDefinition)
                {
                    objectIdx = pObject->mDefinition->mObjectIdx;
                }
                fprintf(stderr,
                        "[objdbg] object %d type %d sprite %d palette %d remap %d: %.2f x %.2f cells at %.1f %.1f z "
                        "%.1f rot %d\n",
                        objectIdx, (int)p->mSpriteTypeEnum, (int)p->mTypeSpriteIdx, (int)p->mPaletteType,
                        (int)p->mRemap, ToF(p->mpVisualShape->mWidth), ToF(p->mpVisualShape->mHeight), ToF(p->mXy.x),
                        ToF(p->mXy.y), ToF(p->mZpos), (int)p->mRotation.rValue);
            }
        }
    }
    // Vegetation, the gang phones, the traffic lights and the other modelled static props: AddStaticObjectModels draws
    // every one of them from the game's object pool each frame (to the view's far plane, not just inside the sprite
    // grid's box), so this hook only hides the sprite here.
    if (Object* pObject = p->AsObject2C())
    {
        if (pObject->mDefinition)
        {
            const int objectIdx = pObject->mDefinition->mObjectIdx;
            const float craneLift = CranePartLift(objectIdx);
            if (craneLift >= 0.0f)
            {
                // A crane part: its sprite is only the top-down picture of the part, drawn by AddCraneArt from the crane
                // pool. Not drawn here (nor seen by this hook at all beyond the drawing range, which is what made the
                // crane appear piece by piece and only up close).
                sSpritesHidden++;
                return true;
            }
            if (StaticPropModel(objectIdx, nullptr) >= 0)
            {
                // The view change's stagger: the prop's sprite card fades out first, its model then comes in from
                // the pool (AddStaticObjectModels) once modelBlend leaves 0.
                if (spriteFade > 0.001f)
                {
                    addBillboard(spriteFade);
                }
                sSpritesHidden++;
                return true;
            }
        }
    }
    // Objects, pick-ups and decoration: lamps, street lights, bins. No models exist for them, so the sprite itself is
    // what the 3D view shows, standing upright where the game would have drawn it.
    const bool drawn = addBillboard();
    sSpritesHidden++;
    return drawn;
}

// The top-down audit walk: the waypoint file the 3D self test takes, walked in the game's own view. It only
// teleports the player (and with it the game's camera) and dumps the frame the game drew, because a texture the 3D
// pass puts on the wrong face or turns the wrong way can only be judged against the picture the original renderer
// makes of the same cells. Files are numbered like the 3D pass's FULLSHOT_EVERY, so the two runs pair up stop by
// stop: REG2_2D_SELFTEST=<file> REG2_2D_SHOT=<base>.png.
namespace
{
struct AuditWaypoint
{
    float mX, mY, mZ;
    int mFrames;
};
AuditWaypoint sAuditWaypoints[256];
int sAuditCount;
int sAuditIndex;
int sAuditFrames;
int sAuditShots;
int sAuditDoneFrames;
bool sAuditParsed;

void ParseTopDownAudit()
{
    sAuditParsed = true;
    const char* pPath = getenv("REG2_2D_SELFTEST");
    if (!pPath)
    {
        return;
    }
    FILE* pFile = fopen(pPath, "r");
    if (!pFile)
    {
        fprintf(stderr, "[topdown-audit] cannot open %s\n", pPath);
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), pFile) && sAuditCount < 256)
    {
        if (line[0] == '#' || line[0] == '\n')
        {
            continue;
        }
        AuditWaypoint waypoint;
        waypoint.mZ = 1.0f;
        waypoint.mFrames = 30;
        const int got = sscanf(line, "%f %f %f %d", &waypoint.mX, &waypoint.mY, &waypoint.mZ, &waypoint.mFrames);
        if (got >= 2)
        {
            sAuditWaypoints[sAuditCount++] = waypoint;
        }
    }
    fclose(pFile);
    fprintf(stderr, "[topdown-audit] %d waypoints from %s\n", sAuditCount, pPath);
}

void DriveTopDownAudit()
{
    if (!sAuditParsed)
    {
        ParseTopDownAudit();
    }
    if (sAuditCount == 0)
    {
        return;
    }
    if (sAuditIndex >= sAuditCount)
    {
        // The walk is over: give the last frame a chance to be presented, then stop like the 3D self test does.
        if (++sAuditDoneFrames >= 4)
        {
            fprintf(stderr, "[topdown-audit] %d stops, %d shots\n", sAuditCount, sAuditShots);
            ExitNow(0);
        }
        return;
    }
    const AuditWaypoint& waypoint = sAuditWaypoints[sAuditIndex];
    Player* pPlayer = gGame_0x40 ? gGame_0x40->mDrawPlayer : nullptr;
    Ped* pPed = pPlayer ? pPlayer->GetCameraModePed() : nullptr;
    Sprite* pSprite = pPed ? pPed->GetSprite() : nullptr;
    // Where the game left the character since the last frame: a cell the game will not let a body stand in pushes it
    // out, and then the game's own view is of somewhere else than the waypoint asked for. Logged so the audit can
    // drop those stops instead of comparing two different places.
    static float sLastX = -1.0f;
    static float sLastY = -1.0f;
    if (pSprite)
    {
        sLastX = ToF(pSprite->mXy.x);
        sLastY = ToF(pSprite->mXy.y);
        pSprite->set_xyz_lazy(Fix16(waypoint.mX), Fix16(waypoint.mY), Fix16(waypoint.mZ));
        if (gViewCamera)
        {
            // The game's own camera eases towards its target every frame, so moving only where it is now leaves the
            // view behind for dozens of frames: the target, the pending target and the last position all have to go
            // with it, or the picture is of somewhere between two stops.
            const Fix16 x(waypoint.mX);
            const Fix16 y(waypoint.mY);
            gViewCamera->mCurPos.mX = x;
            gViewCamera->mCurPos.mY = y;
            gViewCamera->mPrevPos.mX = x;
            gViewCamera->mPrevPos.mY = y;
            gViewCamera->mTargetPos.mX = x;
            gViewCamera->mTargetPos.mY = y;
            gViewCamera->mPendingTargetPos.mX = x;
            gViewCamera->mPendingTargetPos.mY = y;
        }
    }
    if (++sAuditFrames < waypoint.mFrames)
    {
        return;
    }
    sAuditFrames = 0;
    // The camera the game drew with, and the pixels it gives to one cell: the audit uses both to aim the 3D camera at
    // the same place and the same zoom, so a difference in the two pictures is a difference in the tiles.
    fprintf(stderr, "[topdown-audit] stop %d at %.1f %.1f wanted %.1f %.1f cam %.2f %.2f z %.2f zoom %.3f scale %.2f "
                    "sprz %.2f\n",
            sAuditIndex, sLastX, sLastY, waypoint.mX, waypoint.mY,
            gViewCamera ? ToF(gViewCamera->mCurPos.mX) : -1.0f, gViewCamera ? ToF(gViewCamera->mCurPos.mY) : -1.0f,
            gViewCamera ? ToF(gViewCamera->mCurPos.mZ) : 0.0f,
            gViewCamera ? static_cast<float>(gViewCamera->mCurPos.mZoom.ToFloat()) : 0.0f,
            gViewCamera ? static_cast<float>(gViewCamera->mScreenScale.x.ToFloat()) : -1.0f,
            pSprite ? ToF(pSprite->mZpos) : -1.0f);
    // The frame the game itself drew, numbered as the 3D pass numbers its own: %04d from the base name.
    if (const char* pShot = getenv("REG2_2D_SHOT"))
    {
        char path[1200];
        const size_t length = strlen(pShot);
        const int extension = length > 4 ? static_cast<int>(length) - 4 : 0;
        snprintf(path, sizeof(path), "%.*s_%04d%s", extension, pShot, sAuditShots, pShot + extension);
        if (!PortPass3D::SaveLogicalFrame(path))
        {
            fprintf(stderr, "[topdown-audit] could not write %s\n", path);
        }
    }
    sAuditShots++;
    sAuditIndex++;
}

} // namespace

// The frame's light: the time of day, the sun (or the moon) with its eased direction and tint, the sky and the
// weather — the same numbers both views draw with. Called once per frame, by the 3D view's own pass or by the
// top-down view's lighting (TopDownLighting), whichever is drawing.
// The level lighting of the frame (the game's own: day/dusk/night, its ambient and the share of the lamps), kept
// from UpdateLighting for the rest of the frame — the dynamic lights the 3D pass gathers next read it.
static PortDayNight::LevelLighting sLevelLight = {1.0f, 1.0f, 1.0f, 1.0f, 0.0f};

// The frame's moving lights, from the game's own two sources: the level's light grid around this view (the
// very Light objects the top-down view lights its tiles with) and the list the top-down pass handed its renderer
// (the port's lamp glows, the headlights and brake lights, fires and explosions). Both views call this, so the two
// camera modes and their lamp shadow atlases see the same lights.
bool SphereInCameraView(const PortPass3D::Camera& cam, const PortPass3D::Vec3& centre, float radius);
static void EmitLightShafts(const PortPass3D::DynamicLight* pLights, int count);
static void GatherFrameLights(const PortPass3D::Vec3& focus, const PortDayNight::LevelLighting& levelLight)
{
        static const int kFrameLights = 256;
        static PortPass3D::DynamicLight sLights[kFrameLights];
        int count = 0;
        if (levelLight.mLights > 0.001f)
        {
            const float share = levelLight.mLights;
            // Far more than sixty-four lights can be in reach at once (the map alone puts hundreds in a view), so the
            // ones with the most to say about the picture are kept: reach and brightness over the distance from the
            // camera. A lamp over the player beats one two streets away, and a headlight in the view beats both.
            // The area walked is the distance a lamp is drawn at: 160 cells covers the camera's 220-cell far range
            // with the relevant fog falloff, leaving 64 lights for the shader instead of the old 32.
            static PortFrameLight frameLights[4096];
            int frameCount = 0;
            {
                static SLight grid[4096];
                const s32 gridCount = LightGrid::CollectLightsInArea(
                    static_cast<s32>(focus.mX) - kLightReach, static_cast<s32>(focus.mY) - kLightReach,
                    static_cast<s32>(focus.mX) + kLightReach, static_cast<s32>(focus.mY) + kLightReach, grid, 4096);
                for (s32 i = 0; i < gridCount && frameCount < 4096; i++)
                {
                    const SLight& g = grid[i];
                    const float intensity = static_cast<float>(g.field_0 & 0xFF) / 255.0f * share;
                    if (intensity <= 0.001f)
                    {
                        continue;
                    }
                    PortFrameLight& l = frameLights[frameCount++];
                    l.mX = g.field_4_x, l.mY = g.field_8_y, l.mZ = g.field_C_z;
                    l.mR = static_cast<float>((g.field_10_colour >> 16) & 0xFF) / 255.0f * intensity;
                    l.mG = static_cast<float>((g.field_10_colour >> 8) & 0xFF) / 255.0f * intensity;
                    l.mB = static_cast<float>(g.field_10_colour & 0xFF) / 255.0f * intensity;
                    l.mRadius = static_cast<float>((g.field_0 >> 8) & 0xFF) / 255.0f * 8.0f;
                    l.mCeiling = 1e6f;
                    l.mDirX = l.mDirY = l.mWidth = l.mBeam = 0.0f;
                    l.mPriority = 0.0f;  // reG2-3D: the map lights need no boost (see mPriority in frame_lights.hpp)
                }
            }
            {
                // Deduplicating the renderer's submitted lamps used to scan every gathered map light for each one
                // (hundreds x hundreds per frame). A small spatial hash keyed to the 0.05-cell match tolerance makes
                // the lookup constant time. Coordinates are quantised; every neighbouring bucket is checked because
                // two points within 0.05 can straddle a bucket edge.
                constexpr int kHashSize = 8192;
                struct DupSlot
                {
                    int mX, mY, mZ;
                    int mIndex;
                };
                static DupSlot sTable[kHashSize];
                static int sStamp[kHashSize];
                static int sCurrentStamp;
                sCurrentStamp++;
                if (sCurrentStamp <= 0)
                {
                    memset(sStamp, 0, sizeof(sStamp));
                    sCurrentStamp = 1;
                }
                auto cell = [](float v) { return static_cast<int>(floorf(v / 0.05f)); };
                auto bucket = [](int x, int y, int z) {
                    return (x * 73856093) ^ (y * 19349663) ^ (z * 83492791);
                };
                auto insert = [&](int x, int y, int z, int index) {
                    int slot = bucket(x, y, z) & (kHashSize - 1);
                    while (sStamp[slot] == sCurrentStamp)
                    {
                        slot = (slot + 1) & (kHashSize - 1);
                    }
                    sStamp[slot] = sCurrentStamp;
                    sTable[slot].mX = x;
                    sTable[slot].mY = y;
                    sTable[slot].mZ = z;
                    sTable[slot].mIndex = index;
                };
                auto samePosition = [&](int index, const PortFrameLight& s) {
                    const PortFrameLight& o = frameLights[index];
                    return o.mBeam <= 0.0f && fabsf(o.mX - s.mX) < 0.05f && fabsf(o.mY - s.mY) < 0.05f &&
                           fabsf(o.mZ - s.mZ) < 0.05f;
                };
                for (int i = 0; i < frameCount; i++)
                {
                    insert(cell(frameLights[i].mX), cell(frameLights[i].mY), cell(frameLights[i].mZ), i);
                }
                // Turn 609: in the 3D views the game's 2D renderer draws no tiles (SkipsWorld2D), and the port's
                // own lights — car headlights, brake lights, fires, explosions, muzzle flashes — were submitted
                // from that draw (MapRenderer::Draw, PortLights::Submit), so the list read here was empty and the
                // 3D view was lit by the level's grid lights and the neon signs alone. Submit them for this frame
                // here, for the area around the character.
                if (SkipsWorld2D())
                {
                    PortLights::Submit3D(focus.mX, focus.mY);
                }
                static PortFrameLight submitted[256];
                const int submittedCount = port_FrameLights(submitted, 256);
                for (int i = 0; i < submittedCount && frameCount < 4096; i++)
                {
                    const PortFrameLight& s = submitted[i];
                    // The same lamp comes from both sources (the grid is what the map lights live in; the renderer's
                    // list is what the 2D pass submitted from it): a light already taken from the grid is skipped.
                    bool duplicate = false;
                    if (s.mBeam <= 0.0f)
                    {
                        const int cx = cell(s.mX), cy = cell(s.mY), cz = cell(s.mZ);
                        for (int dz = -1; dz <= 1 && !duplicate; dz++)
                        {
                            for (int dy = -1; dy <= 1 && !duplicate; dy++)
                            {
                                for (int dx = -1; dx <= 1 && !duplicate; dx++)
                                {
                                    int slot = bucket(cx + dx, cy + dy, cz + dz) & (kHashSize - 1);
                                    while (sStamp[slot] == sCurrentStamp)
                                    {
                                        if (sTable[slot].mX == cx + dx && sTable[slot].mY == cy + dy &&
                                            sTable[slot].mZ == cz + dz && samePosition(sTable[slot].mIndex, s))
                                        {
                                            duplicate = true;
                                            break;
                                        }
                                        slot = (slot + 1) & (kHashSize - 1);
                                    }
                                }
                            }
                        }
                    }
                    if (!duplicate)
                    {
                        const int index = frameCount;
                        frameLights[frameCount++] = s;
                        if (s.mBeam <= 0.0f)
                        {
                            insert(cell(s.mX), cell(s.mY), cell(s.mZ), index);
                        }
                    }
                }
                // reG2-3D (docs-3d/PLAN-GTA2-RECOMPILED.md): NEON SIGNS — the map objects whose sprite texture is a
                // lit sign (PortLights::NeonLights: the same heuristic the top-down view adds its lights with).
                static float neonOut[64][8];
                const int neonCount = PortLights::NeonLights(static_cast<s32>(focus.mX) - kLightReach,
                                                             static_cast<s32>(focus.mY) - kLightReach,
                                                             static_cast<s32>(focus.mX) + kLightReach,
                                                             static_cast<s32>(focus.mY) + kLightReach, neonOut, 64);
                for (int i = 0; i < neonCount && frameCount < 4096; i++)
                {
                    const float intensity = neonOut[i][7] * share;  // the sign's own strength (a tile sign's area)
                    PortFrameLight& l = frameLights[frameCount++];
                    l.mX = neonOut[i][0], l.mY = neonOut[i][1], l.mZ = neonOut[i][2];
                    l.mR = neonOut[i][3] * intensity;
                    l.mG = neonOut[i][4] * intensity;
                    l.mB = neonOut[i][5] * intensity;
                    l.mRadius = neonOut[i][6];
                    l.mCeiling = 1e6f;
                    l.mDirX = l.mDirY = l.mWidth = l.mBeam = 0.0f;
                    l.mPriority = 2.0f;
                }
            }
            struct ScoredLight
            {
                int mIndex;
                float mScore;
            };
            static ScoredLight candidates[4096];
            // Lights kept last frame get a solid bonus, so a lamp does not swap places with a similar one at the edge
            // of the set (its pool would switch on and off as the character moves by a pixel) and turning the camera
            // does not change the choice at all: the score never looks at the view direction.
            static float sPrevX[kFrameLights];
            static float sPrevY[kFrameLights];
            static int sPrevCount;
            int n = 0;
            for (int i = 0; i < frameCount; i++)
            {
                const PortFrameLight& l = frameLights[i];
                const float dx = l.mX - focus.mX;
                const float dy = l.mY - focus.mY;
                const float bright = l.mR + l.mG + l.mB;
                if (dx * dx + dy * dy > static_cast<float>(kLightReach * kLightReach) || bright <= 0.001f)
                {
                    continue;
                }
                float value = l.mRadius * bright / (sqrtf(dx * dx + dy * dy) + 0.5f);
                // A headlight is a 1.2-cell beam while a street lamp is a 5-cell ball, so the raw reach ranks the
                // car light below dozens of distant lamps and it falls out of the 64 the shader can take. The
                // beam is what the driver actually sees the road by (and what casts the shadow ahead of the car):
                // weight it so the nearest few stay in the frame light set alongside the street lamps.
                if (l.mBeam > 0.5f)
                {
                    value *= 6.0f;
                }
                value *= 1.0f + l.mPriority;  // reG2-3D: NEON SIGNS ask for x3 so they survive the cut
                for (int k = 0; k < sPrevCount; k++)
                {
                    const float px = l.mX - sPrevX[k];
                    const float py = l.mY - sPrevY[k];
                    if (px * px + py * py < 9.0f)
                    {
                        value *= 1.60f;
                        break;
                    }
                }
                candidates[n].mIndex = i;
                candidates[n].mScore = value;
                n++;
            }
            // REG2_3D_LIGHTCOUNT: how many of them the shader may have (default and ceiling: kFrameLights). A busy
            // night street with the full set costs a good part of the frame, so the number has to be measurable.
            static const int sLightCap = [] {
                const char* pCap = getenv("REG2_3D_LIGHTCOUNT");
                const int value = pCap && *pCap ? atoi(pCap) : kFrameLights;
                return value <= 0 ? kFrameLights : (value > kFrameLights ? kFrameLights : value);
            }();
            const int want = n < sLightCap ? n : sLightCap;
            const int top = n < kFrameLights ? n : kFrameLights;
            std::partial_sort(candidates, candidates + top, candidates + n,
                              [](const ScoredLight& a, const ScoredLight& b) { return a.mScore > b.mScore; });
            sPrevCount = 0;
            for (int i = 0; i < want && count < kFrameLights; i++)
            {
                const PortFrameLight& l = frameLights[candidates[i].mIndex];
                PortPass3D::DynamicLight& light = sLights[count++];
                light.mPos = {l.mX, l.mY, l.mZ};
                light.mColour = {l.mR, l.mG, l.mB};
                light.mRange = l.mRadius > 0.06f ? l.mRadius : 0.06f;
                light.mCeiling = l.mCeiling;
                light.mDirX = l.mDirX, light.mDirY = l.mDirY;
                light.mWidth = l.mWidth;
                light.mBeam = l.mBeam;
                sPrevX[sPrevCount] = l.mX;
                sPrevY[sPrevCount] = l.mY;
                sPrevCount++;
            }
        }
        // REG2_3D_LAMPDBG=1: what actually lights this street, once a second. The count alone cannot say whether a
        // white road comes from the sun or from a lamp three cells away.
        static const bool sLampDbg = getenv("REG2_3D_LAMPDBG") != NULL;
        if (sLampDbg)
        {
            static int sLampDbgFrame;
            if ((sLampDbgFrame++ % 30) == 20)
            {
                fprintf(stderr, "[lampdbg] lights share %.2f, %d lights\n", levelLight.mLights, count);
                for (int i = 0; i < count; i++)
                {
                    fprintf(stderr,
                            "[lampdbg]   %d: pos %.2f %.2f %.2f colour %.2f %.2f %.2f range %.1f ceiling %.1f beam %.0f\n",
                            i, sLights[i].mPos.mX, sLights[i].mPos.mY, sLights[i].mPos.mZ, sLights[i].mColour.mX,
                            sLights[i].mColour.mY, sLights[i].mColour.mZ, sLights[i].mRange, sLights[i].mCeiling,
                            sLights[i].mBeam);
                }
            }
        }
        // REG2_3D_TESTBEAM=<x>,<y>[,<dx>,<dy>]: one car-headlight-style beam at a fixed spot, to exercise the
        // beam's lamp shadow pass (and its projection) without waiting for a particular traffic car to arrive.
        static const char* sTestBeam = getenv("REG2_3D_TESTBEAM");
        if (sTestBeam && count < kFrameLights)
        {
            // Semicolon separated entries: x,y,dx,dy[;x,y,dx,dy...].
            const char* pCursor = sTestBeam;
            while (pCursor && *pCursor && count < kFrameLights)
            {
                float bx = focus.mX, by = focus.mY, bdx = 0.0f, bdy = 1.0f;
                const int got = sscanf(pCursor, "%f,%f,%f,%f", &bx, &by, &bdx, &bdy);
                const char* pNext = strchr(pCursor, ';');
                if (got >= 2)
                {
                    PortPass3D::DynamicLight& light = sLights[count++];
                    light.mPos = {bx, by, 2.0f};
                    light.mColour = {0.9f, 0.9f, 0.85f};
                    light.mRange = 1.2f;
                    light.mCeiling = 2.5f;
                    light.mDirX = bdx;
                    light.mDirY = bdy;
                    light.mWidth = 0.06f;
                    light.mBeam = 1.0f;
                }
                pCursor = pNext ? pNext + 1 : nullptr;
            }
        }
        {
            static Uint64 sLastLightTick;
            const Uint64 now = SDL_GetTicks();
            const float dt = sLastLightTick ? static_cast<float>(now - sLastLightTick) / 1000.0f : 0.016f;
            sLastLightTick = now;
            SmoothLights(sLights, &count, dt > 0.2f ? 0.2f : dt, kFrameLights);
        }
        PortPass3D::SetDynamicLights(sLights, count, focus);
        if (sTppOn)
        {
            EmitLightShafts(sLights, count);
        }
}

// Turn 605: light shafts — the lamps the world is already lit with (the frame lights kept above) also get a soft
// additive quad each: a round glow at a lamp's head (slot 11) and a cone along a headlight's beam (slot 10), the
// light the air carries at night. Only the light the shader already knows is drawn — the same colour, position
// and beam the pool on the road comes from — so the shimmer and the night fade follow the world's own lighting,
// and the quads are depth-tested so a wall in front of a lamp hides its glow. The air carries more of it in fog and
// rain: the strength follows the weather's fog density and rain. REG2_3D_LIGHTSHAFT=<f>: 0 turns it off, a number
// scales the strength (default 1); read every frame, so the API `env` command A/Bs it in one process. Third-person
// view only: the top-down frame lays quads flat in the map plane, where the billboard angle has another meaning.
// Turn 654: the halos are hidden by default (they read as round blobs hanging over every lamp) — REG2_3D_LIGHTHALO=1
// brings them back. The cones stay and are sized to the pool the shader lights (reach 0.7·range, the gaussian half
// width 0.06 + 0.58·ahead in SceneLightContribution) instead of the 2.6 × 0.85 range quad that hung in the air.
static void EmitLightShafts(const PortPass3D::DynamicLight* pLights, int count)
{
    if (!PortLighting::Modern() || count <= 0)
    {
        return;
    }
    bool haloOn = false;
    if (const char* pSwitch = getenv("REG2_3D_LIGHTHALO"))
    {
        haloOn = atoi(pSwitch) != 0;
    }
    float strength = 1.0f;
    if (const char* pSwitch = getenv("REG2_3D_LIGHTSHAFT"))
    {
        if (*pSwitch)
        {
            strength = static_cast<float>(atof(pSwitch));
        }
    }
    if (strength <= 0.0f)
    {
        return;
    }
    const PortPass3D::Camera camera = PortPass3D::GetCamera();
    if (!camera.mValid)
    {
        return;
    }
    const PortPass3D::WeatherState weather = PortPass3D::GetWeather();
    // The weather's fog density is 0.0024 on a clear night, about 0.01 in rain and 0.02 in thick fog. `haze` is how
    // much of the light the air shows, `mist` how far the glow spreads (a clear night keeps a tight halo).
    const float haze = (0.72f + 26.0f * weather.mFogDensity + 0.65f * weather.mRain) * strength;
    const float mist = 1.0f + 28.0f * weather.mFogDensity + 0.45f * weather.mRain;
    static const float kReach = 46.0f;
    static const bool sShaftDbg = getenv("REG2_3D_LIGHTSHAFTDBG") != nullptr;
    static int sShaftDbgFrame;
    int emittedHalo = 0, emittedBeam = 0;
    float emittedAlpha = 0.0f;
    for (int i = 0; i < count; i++)
    {
        const PortPass3D::DynamicLight& L = pLights[i];
        const float bright = L.mColour.mX + L.mColour.mY + L.mColour.mZ;
        if (bright < 0.03f)
        {
            continue;
        }
        const float dx = L.mPos.mX - camera.mEye.mX;
        const float dy = L.mPos.mY - camera.mEye.mY;
        const float dz = L.mPos.mZ - camera.mEye.mZ;
        const float dist2 = dx * dx + dy * dy + dz * dz;
        if (dist2 > kReach * kReach)
        {
            continue;
        }
        // Nearer lamps glow brighter: the same inverse falloff the lights score with, gentle enough that a row of
        // street lamps keeps its far members.
        const float fade = kReach / (kReach + sqrtf(dist2));
        // The light's own head seen through the night air: a beam's halo is the bulb at the headlight, an ordinary
        // lamp's is the bulb of the lamp. Hidden by default since turn 654 (REG2_3D_LIGHTHALO=1 brings them back).
        if (haloOn)
        {
            const float size = (L.mBeam > 0.5f ? 0.75f : 0.50f + 0.17f * L.mRange) * mist;
            if (SphereInCameraView(camera, L.mPos, size * 0.5f + 0.2f))
            {
                const float col[4] = {L.mColour.mX, L.mColour.mY, L.mColour.mZ,
                                      (L.mBeam > 0.5f ? 0.52f : 0.48f) * haze * fade};
                PortModels3DDraw::AddEffect(11, L.mPos.mX, L.mPos.mY, L.mPos.mZ, size, size, 0.0f, col, true);
                emittedHalo++;
                emittedAlpha += col[3];
            }
        }
        const float dlen = sqrtf(L.mDirX * L.mDirX + L.mDirY * L.mDirY);
        if (L.mBeam > 0.5f && dlen > 1e-4f)
        {
            // A beam (a headlight, a brake light): a camera-plane quad through the middle of the beam, its length
            // the beam's own foreshortened by the view angle (dot with the camera's right/up axes) and its angle
            // the screen direction of the beam. The quad is a billboard at one depth, so the perspective between
            // the two ends is ignored — a soft additive glow does not show it. A beam pointing straight at the
            // camera (or away) projects to nothing: there is no cone.
            const float ndx = L.mDirX / dlen, ndy = L.mDirY / dlen;
            const float vx = ndx * camera.mRight.mX + ndy * camera.mRight.mY;
            const float vy = ndx * camera.mUp.mX + ndy * camera.mUp.mY;
            const float foreshorten = sqrtf(vx * vx + vy * vy);
            // Turn 654: sized to the pool the shader actually lights — the cone reaches 0.7·range along the beam
            // (its gaussian half width is 0.06 + 0.58·ahead) — instead of the 2.6·range long, 0.85·range wide quad
            // that hung in the air well past the light on the road.
            const float len = (L.mRange > 0.4f ? L.mRange * 0.75f : 1.2f) * (0.85f + 0.15f * mist);
            const float wide = (L.mRange * 0.30f + 0.30f) * mist;
            const float length = len * foreshorten;
            const float mx = L.mPos.mX + ndx * (len * 0.5f);
            const float my = L.mPos.mY + ndy * (len * 0.5f);
            const float mz = L.mPos.mZ + 0.22f;
            if (foreshorten > 0.30f && SphereInCameraView(camera, {mx, my, mz}, 0.5f * length + wide))
            {
                const float col[4] = {L.mColour.mX, L.mColour.mY, L.mColour.mZ, 0.50f * haze * fade};
                PortModels3DDraw::AddEffect(10, mx, my, mz, length, wide, atan2f(vy, vx), col, true);
                emittedBeam++;
                emittedAlpha += col[3];
            }
        }
    }
    if (sShaftDbg && (sShaftDbgFrame++ % 60) == 0)
    {
        fprintf(stderr, "[shaftdbg] frame %d: %d lights -> %d halos, %d beams (sum alpha %.2f, haze %.2f)\n",
                sShaftDbgFrame, count, emittedHalo, emittedBeam, emittedAlpha, haze);
    }
}

static void UpdateLighting(const PortPass3D::Vec3& focus)
{
    // The time of day belongs to the game: the day/night cycle (its length and start hour in the options), or a
    // fixed NOON/DUSK look when LIGHTING is not on the cycle. The 3D view reads the same state the top-down tiles
    // are drawn with instead of keeping a clock and a sun of its own.
    PortDayNight::LevelLighting levelLight = PortDayNight::Lighting();
    if (const char* pHour = getenv("REG2_3D_HOUR"))
    {
        // Debug override: a fixed hour of the cycle, for looking at the lighting without waiting for the clock.
        levelLight = PortDayNight::LightingAtHour(static_cast<float>(atof(pHour)));
    }
    float hour = PortDayNight::Hour();
    if (const char* pHour = getenv("REG2_3D_HOUR"))
    {
        hour = static_cast<float>(atof(pHour));
    }
    else if (!PortSettings::DayNightCycle())
    {
        // A fixed look: NOON stands at midday, DUSK at the dusk the sky's own curve knows.
        hour = levelLight.mDay > 0.5f ? 12.0f : 18.5f;
    }
    {
        static bool sLightLogged;
        static float sLastDay = -1.0f;
        if (!sLightLogged || fabsf(levelLight.mDay - sLastDay) > 0.25f)
        {
            sLightLogged = true;
            sLastDay = levelLight.mDay;
            LogLine("[render3d] lighting: hour %.2f, day %.2f, lights %.2f, ambient %.3f %.3f %.3f (LIGHTING "
                    "%s, game lighting %d)\n",
                    hour, levelLight.mDay, levelLight.mLights, levelLight.mAmbientR, levelLight.mAmbientG,
                    levelLight.mAmbientB, PortSettings::DayNightCycle() ? "CYCLE" : "fixed", gLighting);
        }
    }
    // One more filter on top of the curve: the clock's own ticks can come in bursts (the game advances them on its
    // own schedule), and the sun is eased towards what the clock says instead of jumping to it. A quarter of the gap
    // per 60 Hz frame is about a third of a second — invisible as a transition, fatal to a step.
    PortPass3D::Sun computed = SunForState(hour, levelLight, focus);
    static PortPass3D::Sun sSun;
    static bool sSunReady;
    PortPass3D::Sun sun = computed;
    if (sSunReady)
    {
        const float k = 0.22f;
        const auto ease = [k](float from, float to) { return from + (to - from) * k; };
        sun.mToSun = {ease(sSun.mToSun.mX, computed.mToSun.mX), ease(sSun.mToSun.mY, computed.mToSun.mY),
                      ease(sSun.mToSun.mZ, computed.mToSun.mZ)};
        sun.mColour = {ease(sSun.mColour.mX, computed.mColour.mX), ease(sSun.mColour.mY, computed.mColour.mY),
                       ease(sSun.mColour.mZ, computed.mColour.mZ)};
        sun.mAmbient = {ease(sSun.mAmbient.mX, computed.mAmbient.mX), ease(sSun.mAmbient.mY, computed.mAmbient.mY),
                        ease(sSun.mAmbient.mZ, computed.mAmbient.mZ)};
        sun.mAmbientSky = {ease(sSun.mAmbientSky.mX, computed.mAmbientSky.mX),
                           ease(sSun.mAmbientSky.mY, computed.mAmbientSky.mY),
                           ease(sSun.mAmbientSky.mZ, computed.mAmbientSky.mZ)};
        sun.mAmbientGround = {ease(sSun.mAmbientGround.mX, computed.mAmbientGround.mX),
                              ease(sSun.mAmbientGround.mY, computed.mAmbientGround.mY),
                              ease(sSun.mAmbientGround.mZ, computed.mAmbientGround.mZ)};
        sun.mAmbientHemi = ease(sSun.mAmbientHemi, computed.mAmbientHemi);
        sun.mShadeLo = ease(sSun.mShadeLo, computed.mShadeLo);
        sun.mSky = {ease(sSun.mSky.mX, computed.mSky.mX), ease(sSun.mSky.mY, computed.mSky.mY),
                    ease(sSun.mSky.mZ, computed.mSky.mZ)};
        const float len = sqrtf(sun.mToSun.mX * sun.mToSun.mX + sun.mToSun.mY * sun.mToSun.mY +
                                sun.mToSun.mZ * sun.mToSun.mZ);
        if (len > 1e-4f)
        {
            sun.mToSun.mX /= len;
            sun.mToSun.mY /= len;
            sun.mToSun.mZ /= len;
        }
    }
    else
    {
        sSunDayWeightEased = sSunDayWeight;
    }
    sSunDayWeightEased += (sSunDayWeight - sSunDayWeightEased) * 0.22f;
    sSun = sun;
    sSunReady = true;
    PortPass3D::SetSun(sun);
    // The directional map runs at night too, but under the moon it is rendered with a much wider PCF kernel
    // (uShadowSoft through SetNight) and the soft uShadeLo: a weak light gives a diffuse shadow instead of the hard
    // sunset-like box that made it read wrong before. The lamps' own perspective maps still do the sharp work.
    PortPass3D::SetSunShadowsEnabled(true);
    PortPass3D::SetNight(1.0f - sSunDayWeightEased);
    PortPass3D::SetLampGroundQuery(&LampGroundZ);

    // The weather sits on top of the clock: REG2_3D_WEATHER=clear|overcast|fog|rain fixes it, "auto" cycles through
    // the presets every few minutes. Unset leaves it as it is (clear at start).
    if (const char* pWeather = getenv("REG2_3D_WEATHER"))
    {
        PortPass3D::SetWeather(pWeather);
    }
    {
        static Uint64 sLastTick;
        const Uint64 now = SDL_GetTicks();
        const float seconds = sLastTick ? static_cast<float>(now - sLastTick) / 1000.0f : 0.0f;
        sLastTick = now;
        PortPass3D::UpdateWeather(seconds);
    }
    sLevelLight = levelLight;
}

// The 3D view is a third-person one: positional sound only makes sense there, and the game's own option (the
// `do_3d_sound` sound setting) is off on a fresh registry. Turning the view on turns the 3D provider on with it, but
// leaving the view does not switch it off: Set3DSound reinitialises the sample manager (Terminate/Reset3DSamples) and
// cuts every voice already playing, which is what made sounds go missing when the view was toggled. The provider
// stays on once enabled; the top-down view only resets the listener pose (Miles3D_SetListenerPose) and the game's
// own 3D SOUND option can still switch it off explicitly.
void UpdateSound3DMode(bool tpp)
{
    if (!tpp)
    {
        return;
    }
    static bool sEnabled;
    if (sEnabled)
    {
        return;
    }
    if (gRoot_sound.Get3DSound() || gRoot_sound.Set3DSound(1))
    {
        sEnabled = true;
    }
}

// Where the 3D view hears from: its own camera. The game's sound listener stays on the character (the sounds are
// handed to the 3D provider relative to it and the top-down view looks straight down), so only the difference between
// the two goes over: the camera's place relative to that point and where it looks (see Miles3D_SetListenerPose).
void UpdateSoundListener(const PortPass3D::Camera& camera, Ped* pPed)
{
    if (!pPed)
    {
        Miles3D_SetListenerPose(false, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f);
        return;
    }
    float baseX = ToF(pPed->get_cam_x());
    float baseY = ToF(pPed->get_cam_y());
    float baseZ = ToF(pPed->get_cam_z());
    if (Car* pCar = pPed->get_car())
    {
        Fix16 x = 0, y = 0, z = 0;
        pCar->GetXYZ(&x, &y, &z);
        baseX = ToF(x);
        baseY = ToF(y);
        baseZ = ToF(z);
    }
    // The sounds are handed over in the plane of that point (sound_obj's listener), so the camera's height above
    // it is the difference (the street is not at z = 0: the blocks sit at their own levels).
    const float height = camera.mEye.mZ - baseZ;
    Miles3D_SetListenerPose(true, camera.mEye.mX - baseX, camera.mEye.mY - baseY, height, camera.mFwd.mX,
                            camera.mFwd.mY, camera.mFwd.mZ, camera.mUp.mX, camera.mUp.mY, camera.mUp.mZ);
    if (getenv("REG2_3D_SOUNDDBG"))
    {
        // The listener the 3D provider was given, against the game's own: the camera is behind the character looking
        // at him, so the offset has to point back along the view and the look direction has to be the camera's.
        static int sFrame;
        if ((sFrame++ % 60) == 0)
        {
            LogLine("[sound3d] listener at camera: rel %.2f %.2f (height %.2f), fwd %.2f %.2f %.2f, up %.2f %.2f %.2f, "
                    "3d sound %d, spatial %d\n",
                    camera.mEye.mX - baseX, camera.mEye.mY - baseY, height, camera.mFwd.mX, camera.mFwd.mY,
                    camera.mFwd.mZ, camera.mUp.mX, camera.mUp.mY, camera.mUp.mZ, gRoot_sound.Get3DSound() ? 1 : 0,
                    port_Sound3DSpatial() ? 1 : 0);
        }
    }
}

// The environment the commands below write: POSIX and Windows spell it differently, and the rest of the port reads
// it with getenv on both.
static void ApiSetEnv(const char* pName, const char* pValue)
{
#if defined(_WIN32)
    _putenv_s(pName, pValue ? pValue : "");
#else
    if (pValue)
    {
        setenv(pName, pValue, 1);
    }
    else
    {
        unsetenv(pName);
    }
#endif
}

// REG2_3D_API: the commands a test script drives the running game with (see testapi.hpp). One line in, one line
// out; the camera and the player are the ones the frame is built from, so a script sees what a player would.
//   state                                the frame, the view, the player and the camera as they are now
//   tp <x> <y> [z]                       put the player down at a cell, the game's camera with him
//   view <2d|tpp>                        the classic top-down view or the behind-the-back one, without the dive
//   cam <x> <y> <z> | cam off            look at a cell instead of the player (the camera orbits that point)
//   yaw <rad> | pitch <rad> | dist <c>   the orbit the camera is held at, over the mouse and the environment
//   camfree <0|1>                        the camera may pass through walls (1) or is pulled in by them (0)
//   topdown <on|off> [dist]              the audit camera: straight above the character, north up
//   hour <h>                             the hour of the day/night cycle the world is lit at
//   key <scancode> <0|1>                 a key held down or let go, for the game's own controls
//   mouse <x> <y> <move|down|up|click|right|wheel> [n]  a mouse event at a point of the game's frame, for the menus
//   pick <u> <v>                         what the 3D view has under that point of the frame (u across, v down, 0..1)
//   env <name> [<value>]                 a switch of the 3D view set or cleared while the game runs, for a measurement
//                                        that turns one thing off and on in the same run
//   shot <file.png>                      the next composed frame, answered once the file is written
//   vksky <file.png>                     the next 3D sky from the Vulkan backend (vk3d.cpp), same camera and values
//   vkworld <file.png>                   the next 3D world pass from the Vulkan backend (V1, docs-3d/VULKAN-3D.md)
//   glworld <file.png>                   the GL 3D target right after the world draw, the vkworld comparison picture
//   vkmodels <file.png>                  the next 3D world + model pass from the Vulkan backend (V2)
//   glmodels <file.png>                  the GL 3D target right after the model draw, the vkmodels comparison picture
//   vkreflect <file.png>                 the next water reflection target rendered by the Vulkan backend
//   vkpost <file.png>                    the next 3D world + models + post pass from the Vulkan backend (V4)
//   glpost <file.png>                    the GL post-processed picture right after the post draw, the vkpost reference
//   quit                                 exit the process
// The commands that only poke the environment (hour, topdown, cam, camfree) write it, so every path that already
// reads those variables - the 2D view's lighting included - sees them without a second copy of the logic.
void ApiCommand(const char* pCommand, char* pReply, int replySize)
{
    float a = 0.0f, b = 0.0f, c = 0.0f;
    Player* pPlayer = gGame_0x40 ? gGame_0x40->mDrawPlayer : nullptr;
    Ped* pPed = pPlayer ? pPlayer->GetCameraModePed() : nullptr;
    Sprite* pSprite = pPed ? pPed->GetSprite() : nullptr;
    if (strcmp(pCommand, "state") == 0)
    {
        const float px = pSprite ? ToF(pSprite->mXy.x) : 0.0f;
        const float py = pSprite ? ToF(pSprite->mXy.y) : 0.0f;
        const float pz = pSprite ? ToF(pSprite->mZpos) : 0.0f;
        // reG2-3D (docs-3d/PLAN-GTA2-FRONTEND-FIX.md): rot is the player's own facing, for the mouse aim's checks
        snprintf(pReply, static_cast<size_t>(replySize),
                 "ok frame=%d view=%s renderer=%s pos=%.2f %.2f %.2f yaw=%.3f pitch=%.3f dist=%.2f camfree=%d topdown=%d fps=%u steps=%u rot=%d",
                 sFrameCounter, sView3DOn ? "tpp" : "2d",
                 PortOptions3D::VulkanRenderer() ? "vulkan" : "opengl", px, py, pz, sYaw, sPitch, sDistance,
                 getenv("REG2_3D_NOCAMCOLLIDE") != nullptr ? 1 : 0,
                 getenv("REG2_3D_TOPDOWN3D") != nullptr ? 1 : 0, static_cast<unsigned>(PortFrameLoop::Fps()),
                 static_cast<unsigned>(PortFrameLoop::StepCount()), pSprite ? pSprite->mRotation.rValue : -1);
        return;
    }
    if (sscanf(pCommand, "tp %f %f %f", &a, &b, &c) >= 2)
    {
        if (!pSprite)
        {
            snprintf(pReply, static_cast<size_t>(replySize), "err no player");
            return;
        }
        float z = 2.0f;
        if (sscanf(pCommand, "tp %f %f %f", &a, &b, &c) == 3)
        {
            z = c;
        }
        pSprite->set_xyz_lazy(Fix16(a), Fix16(b), Fix16(z));
        if (gViewCamera)
        {
            const Fix16 fx(a), fy(b);
            gViewCamera->mCurPos.mX = fx;
            gViewCamera->mCurPos.mY = fy;
            gViewCamera->mPrevPos.mX = fx;
            gViewCamera->mPrevPos.mY = fy;
            gViewCamera->mTargetPos.mX = fx;
            gViewCamera->mTargetPos.mY = fy;
            gViewCamera->mPendingTargetPos.mX = fx;
            gViewCamera->mPendingTargetPos.mY = fy;
        }
        snprintf(pReply, static_cast<size_t>(replySize), "ok tp %.2f %.2f %.2f", a, b, z);
        return;
    }
    if (strncmp(pCommand, "view ", 5) == 0)
    {
        const char* pView = pCommand + 5;
        const bool tpp = strncmp(pView, "tpp", 3) == 0 || strncmp(pView, "3d", 2) == 0;
        // Switched at once: the dive belongs to the V key, a script wants the frame it asked for.
        sSwoop = 1.0f;
        sSwoopDir = 0;
        sView3DOn = tpp ? 1 : 0;
        PortOptions3D::SetView3DEnabled(tpp);
        if (tpp)
        {
            sSnapYaw = true;
        }
        snprintf(pReply, static_cast<size_t>(replySize), "ok view %s", tpp ? "tpp" : "2d");
        return;
    }
    if (sscanf(pCommand, "cam %f %f %f", &a, &b, &c) == 3)
    {
        char text[96];
        snprintf(text, sizeof(text), "%g,%g,%g", a, b, c);
        ApiSetEnv("REG2_3D_CAMAT", text);
        snprintf(pReply, static_cast<size_t>(replySize), "ok cam %s", text);
        return;
    }
    if (strcmp(pCommand, "cam off") == 0)
    {
        ApiSetEnv("REG2_3D_CAMAT", nullptr);
        snprintf(pReply, static_cast<size_t>(replySize), "ok cam off");
        return;
    }
    if (strncmp(pCommand, "camfree ", 8) == 0)
    {
        if (atoi(pCommand + 8) != 0)
        {
            ApiSetEnv("REG2_3D_NOCAMCOLLIDE", "1");
        }
        else
        {
            ApiSetEnv("REG2_3D_NOCAMCOLLIDE", nullptr);
        }
        snprintf(pReply, static_cast<size_t>(replySize), "ok camfree %d", atoi(pCommand + 8) != 0 ? 1 : 0);
        return;
    }
    if (strncmp(pCommand, "topdown ", 8) == 0)
    {
        const char* pRest = pCommand + 8;
        if (strncmp(pRest, "off", 3) == 0)
        {
            ApiSetEnv("REG2_3D_TOPDOWN3D", nullptr);
            ApiSetEnv("REG2_3D_TOPDOWNDIST", nullptr);
            snprintf(pReply, static_cast<size_t>(replySize), "ok topdown off");
            return;
        }
        ApiSetEnv("REG2_3D_TOPDOWN3D", "1");
        float dist = 0.0f;
        if (sscanf(pRest, "on %f", &dist) == 1 || sscanf(pRest, "%f", &dist) == 1)
        {
            char text[32];
            snprintf(text, sizeof(text), "%g", dist);
            ApiSetEnv("REG2_3D_TOPDOWNDIST", text);
        }
        else
        {
            ApiSetEnv("REG2_3D_TOPDOWNDIST", nullptr);
        }
        const char* pDown = getenv("REG2_3D_TOPDOWNDIST");
        snprintf(pReply, static_cast<size_t>(replySize), "ok topdown on %s", pDown ? pDown : "tilted");
        return;
    }
    if (strncmp(pCommand, "hour ", 5) == 0)
    {
        ApiSetEnv("REG2_3D_HOUR", pCommand + 5);
        snprintf(pReply, static_cast<size_t>(replySize), "ok hour %s", pCommand + 5);
        return;
    }
    if (sscanf(pCommand, "yaw %f", &a) == 1 || sscanf(pCommand, "pitch %f", &a) == 1 ||
        sscanf(pCommand, "dist %f", &a) == 1)
    {
        if (!sApiCamera)
        {
            sApiCamera = true;
            sApiYaw = sYaw;
            sApiPitch = sPitch;
            sApiDistance = sDistance;
        }
        if (pCommand[0] == 'y')
        {
            sApiYaw = a;
        }
        else if (pCommand[0] == 'p')
        {
            sApiPitch = a;
        }
        else
        {
            sApiDistance = a;
        }
        snprintf(pReply, static_cast<size_t>(replySize), "ok camera %.3f %.3f %.2f", sApiYaw, sApiPitch,
                 sApiDistance);
        return;
    }
    if (strcmp(pCommand, "camera auto") == 0 || strcmp(pCommand, "camera off") == 0)
    {
        sApiCamera = false;
        snprintf(pReply, static_cast<size_t>(replySize), "ok camera auto");
        return;
    }
    {
        int scanCode = 0, down = 0;
        if (sscanf(pCommand, "key %i %i", &scanCode, &down) == 2)
        {
            port_PushKey(static_cast<unsigned>(scanCode), down != 0);
            snprintf(pReply, static_cast<size_t>(replySize), "ok key %d %d", scanCode, down);
            return;
        }
    }
    {
        // A mouse event at a point of the game's frame, for the menus and the map: the events the window's pump would
        // hand port_OnInputEvent, so a script drives the pause menu's tabs, rows, sliders and map as a player does.
        float mx = 0.0f, my = 0.0f;
        char action[16] = "";
        int arg = 0;
        if (sscanf(pCommand, "mouse %f %f %15s %i", &mx, &my, action, &arg) >= 3)
        {
            int winW = 0, winH = 0, frameW = 0, frameH = 0;
            if (SDL_Window* pWindow = port_MainSDLWindow())
            {
                SDL_GetWindowSize(pWindow, &winW, &winH);
            }
            port_FrameSize(&frameW, &frameH);
            // The frame is centred in the window at its aspect ratio (GLRenderer::Present, mouse.cpp's port_MousePos).
            const float scale = winW > 0 && winH > 0 && frameW > 0 && frameH > 0
                                    ? fminf(static_cast<float>(winW) / frameW, static_cast<float>(winH) / frameH)
                                    : 1.0f;
            const float wx = (winW - frameW * scale) / 2 + mx * scale;
            const float wy = (winH - frameH * scale) / 2 + my * scale;
            auto send = [&](Uint32 type, int button, int notches) {
                SDL_Event e;
                SDL_zero(e);
                e.type = type;
                if (type == SDL_EVENT_MOUSE_MOTION)
                {
                    e.motion.x = wx;
                    e.motion.y = wy;
                    e.motion.xrel = 1;
                    e.motion.yrel = 1;
                }
                else if (type == SDL_EVENT_MOUSE_WHEEL)
                {
                    e.wheel.y = static_cast<float>(notches);
                }
                else
                {
                    e.button.x = wx;
                    e.button.y = wy;
                    e.button.button = button;
                    e.button.clicks = 1;
                }
                port_OnInputEvent(e);
            };
            const int button = strcmp(action, "right") == 0 ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
            send(SDL_EVENT_MOUSE_MOTION, 0, 0);
            if (strcmp(action, "wheel") == 0)
            {
                send(SDL_EVENT_MOUSE_WHEEL, 0, arg ? arg : 1);
            }
            else if (strcmp(action, "down") == 0)
            {
                send(SDL_EVENT_MOUSE_BUTTON_DOWN, button, 0);
            }
            else if (strcmp(action, "up") == 0)
            {
                send(SDL_EVENT_MOUSE_BUTTON_UP, button, 0);
            }
            else if (strcmp(action, "click") == 0 || strcmp(action, "right") == 0)
            {
                send(SDL_EVENT_MOUSE_BUTTON_DOWN, button, 0);
                send(SDL_EVENT_MOUSE_BUTTON_UP, button, 0);
            }
            else if (strcmp(action, "move") != 0)
            {
                snprintf(pReply, static_cast<size_t>(replySize), "err mouse action: move, down, up, click, right, wheel");
                return;
            }
            snprintf(pReply, static_cast<size_t>(replySize), "ok mouse %.1f %.1f %s", mx, my, action);
            return;
        }
    }
    if (sscanf(pCommand, "pick %f %f", &a, &b) == 2)
    {
        // What the 3D view has under a point of the frame: the numbers the debug reticle shows, so a script can ask
        // "what is this pixel" instead of a screenshot having to be read by eye. u across, v down, both 0..1.
        PortWorld3D::PickResult hit = {};
        if (PortWorld3D::PickAt(a, b, &hit) && hit.mHit)
        {
            snprintf(pReply, static_cast<size_t>(replySize),
                     "ok pick %.2f %.2f %.2f cell %.0f %.0f lvl %.0f normal %.2f %.2f %.2f tile %d cutout %d", hit.mPoint[0],
                     hit.mPoint[1], hit.mPoint[2], floorf(hit.mPoint[0]), floorf(hit.mPoint[1]),
                     floorf(hit.mPoint[2]), hit.mNormal[0], hit.mNormal[1], hit.mNormal[2], hit.mTileNumber,
                     hit.mAlpha ? 1 : 0);
        }
        else
        {
            snprintf(pReply, static_cast<size_t>(replySize), "ok pick none");
        }
        return;
    }
    if (strncmp(pCommand, "shot ", 5) == 0)
    {
        PortTestApi::RequestShot(pCommand + 5);
        pReply[0] = 0;  // answered when the frame is written (PortPass3D::DumpFullFrame)
        return;
    }
    if (strncmp(pCommand, "vksky ", 6) == 0)
    {
#if defined(REG2_VK3D)
        // The 3D view's sky through the Vulkan backend (vk3d.cpp): the same camera and values as the GL sky, so the
        // two pictures can be compared (docs-3d/VULKAN-3D.md).
        PortTestApi::RequestVkSky(pCommand + 6);
        pReply[0] = 0;  // answered when the Vulkan sky is written
#else
        snprintf(pReply, static_cast<size_t>(replySize), "err vksky: this build has no Vulkan backend");
#endif
        return;
    }
    if (strncmp(pCommand, "vkworld ", 8) == 0)
    {
#if defined(REG2_VK3D)
        // The Vulkan world pass (V1): the same camera, sky and lighting the GL world draw is handed this frame.
        PortTestApi::RequestVkWorld(pCommand + 8);
        pReply[0] = 0;  // answered when the Vulkan world is written
#else
        snprintf(pReply, static_cast<size_t>(replySize), "err vkworld: this build has no Vulkan backend");
#endif
        return;
    }
    if (strncmp(pCommand, "glworld ", 8) == 0)
    {
        // The GL 3D target right after the world draw: the reference the Vulkan world pass is compared against.
        PortTestApi::RequestGlWorld(pCommand + 8);
        pReply[0] = 0;  // answered when the picture is written
        return;
    }
    if (strncmp(pCommand, "vkmodels ", 9) == 0)
    {
#if defined(REG2_VK3D)
        // The Vulkan world + model pass (V2): the same models, materials and bones the GL model pass draws.
        PortTestApi::RequestVkModels(pCommand + 9);
        pReply[0] = 0;  // answered when the Vulkan picture is written
#else
        snprintf(pReply, static_cast<size_t>(replySize), "err vkmodels: this build has no Vulkan backend");
#endif
        return;
    }
    if (strncmp(pCommand, "glmodels ", 9) == 0)
    {
        // The GL 3D target right after the model draw: the reference the Vulkan model pass is compared against.
        PortTestApi::RequestGlModels(pCommand + 9);
        pReply[0] = 0;  // answered when the picture is written
        return;
    }
    if (strncmp(pCommand, "vkreflect ", 10) == 0)
    {
#if defined(REG2_VK3D)
        // The water mirror target through the Vulkan backend (the reference is REG2_3D_REFLECTIONSHOT).
        PortTestApi::RequestVkReflect(pCommand + 10);
        pReply[0] = 0;  // answered when the Vulkan picture is written
#else
        snprintf(pReply, static_cast<size_t>(replySize), "err vkreflect: this build has no Vulkan backend");
#endif
        return;
    }
    if (strncmp(pCommand, "vkpost ", 7) == 0)
    {
#if defined(REG2_VK3D)
        // The Vulkan world + models + post pass (V4); the reference is the GL post target (`glpost`).
        PortTestApi::RequestVkPost(pCommand + 7);
        pReply[0] = 0;  // answered when the Vulkan picture is written
#else
        snprintf(pReply, static_cast<size_t>(replySize), "err vkpost: this build has no Vulkan backend");
#endif
        return;
    }
    if (strncmp(pCommand, "glpost ", 7) == 0)
    {
        // The GL post-processed picture (the game's own target right after the post draw, before the HUD).
        PortTestApi::RequestGlPost(pCommand + 7);
        pReply[0] = 0;  // answered when the picture is written
        return;
    }
    {
        char name[64];
        int consumed = 0;
        if (sscanf(pCommand, "env %63s%n", name, &consumed) == 1)
        {
            const char* pValue = pCommand + consumed;
            while (*pValue == ' ')
            {
                pValue++;
            }
            ApiSetEnv(name, *pValue ? pValue : nullptr);
            snprintf(pReply, static_cast<size_t>(replySize), "ok env %s %s", name, *pValue ? pValue : "(unset)");
            return;
        }
    }
    if (strcmp(pCommand, "quit") == 0)
    {
        fprintf(stderr, "[testapi] quit\n");
        PortTestApi::Reply("ok quit");
        SDL_Delay(120);  // the worker thread's turn to write the answer out before the process goes
        ExitNow(0);
    }
    snprintf(pReply, static_cast<size_t>(replySize), "err unknown command: %s", pCommand);
}

// True when a sphere can touch what the camera sees: in front of the near plane and inside the view cone expanded by
// the sphere's radius. Conservative on purpose — a light that just misses the test is simply drawn as before.
bool SphereInCameraView(const PortPass3D::Camera& cam, const PortPass3D::Vec3& centre, float radius)
{
    const float dx = centre.mX - cam.mEye.mX;
    const float dy = centre.mY - cam.mEye.mY;
    const float dz = centre.mZ - cam.mEye.mZ;
    const float z = dx * cam.mFwd.mX + dy * cam.mFwd.mY + dz * cam.mFwd.mZ;
    if (z < -radius)
    {
        return false;
    }
    const float x = dx * cam.mRight.mX + dy * cam.mRight.mY + dz * cam.mRight.mZ;
    const float y = dx * cam.mUp.mX + dy * cam.mUp.mY + dz * cam.mUp.mZ;
    const float halfW = cam.mTanHalfFov * cam.mAspect;
    const float halfH = cam.mTanHalfFov;
    const float depth = z + radius > 0.0f ? z + radius : 0.0f;
    // The cone's cross-section at the sphere's front edge plus the radius either way: a square expansion of it.
    if (fabsf(x) > depth * halfW * 1.15f + radius)
    {
        return false;
    }
    if (fabsf(y) > depth * halfH * 1.15f + radius)
    {
        return false;
    }
    return true;
}

void PresentTpp()
{
    // REG2_3D_API: the command socket, once a frame and before anything else, so a command sent during a 2D frame
    // is answered there too (the view switch has to work while the 3D view is off).
    if (getenv("REG2_3D_API"))
    {
        static bool sApiStarted;
        if (!sApiStarted)
        {
            sApiStarted = true;
            PortTestApi::Start(atoi(getenv("REG2_3D_API")));
        }
        PortTestApi::Poll(ApiCommand);
    }
    {
        // The frame time, which the gait needs: a body's stride is a distance, and a distance per frame is a speed.
        // Nanoseconds, not milliseconds: at a few hundred frames a second the millisecond clock reads 0 and the gait
        // took a made-up 1/60 s for every other frame, which pulled the speed it measured down towards a walk.
        static Uint64 sLastTickNs;
        const Uint64 nowNs = SDL_GetTicksNS();
        sWalkDt = sLastTickNs ? static_cast<float>(nowNs - sLastTickNs) * 1e-9f : 1.0f / 60.0f;
        sLastTickNs = nowNs;
        if (sWalkDt <= 0.0f || sWalkDt > 0.25f)
        {
            sWalkDt = 1.0f / 60.0f;
        }
        const Uint64 now = SDL_GetTicks();
        sFrameCounter++;
        PortModels3DDraw::SetClock(static_cast<float>(now) / 1000.0f);
    }
    PortDebug3D::BeginFrame();
    PollToggle();
    // The view change's camera dive: one clock for both directions, and the top-down view comes back when the
    // camera has climbed all the way up.
    if (sSwoopDir != 0)
    {
        sSwoop += sSwoopDir * (sWalkDt / kSwoopSeconds);
        if (sSwoopDir > 0 && sSwoop >= 1.0f)
        {
            sSwoop = 1.0f;
            sSwoopDir = 0;
        }
        else if (sSwoopDir < 0 && sSwoop <= 0.0f)
        {
            sSwoop = 0.0f;
            sSwoopDir = 0;
            sView3DOn = 0;
            // The 3D picture gives way next frame to the top-down frame — the same 3D pipeline with the game's
            // sprites (turn 486), or the classic 2D frame with REG2_3D_TD2D: the veil fades out over it.
            sVeilAfter = 1.0f;
            PortOptions3D::SetView3DEnabled(false);
            const bool topDownSprites = getenv("REG2_3D_TD2D") == nullptr || getenv("REG2_3D_SPRITES") != nullptr;
            LogLine("[render3d] view: top-down (sprites); models %d, sprite stand-ins %d, world %d, pass %d\n",
                    PortModels3D::Count(), topDownSprites ? 1 : 0, PortWorld3D::HasGeometry() ? 1 : 0,
                    PortPass3D::Ready() ? 1 : 0);
        }
    }
    // The veil decays on its own clock instead of the swoop's: it starts at the swap and has to keep running into
    // the 2D frame that follows (PresentTpp returns early there, after this point).
    if (sVeilAfter > 0.0f)
    {
        sVeilAfter -= sWalkDt / kVeilAfterSeconds;
        if (sVeilAfter < 0.0f)
        {
            sVeilAfter = 0.0f;
        }
    }
    // REG2_3D_VEILDBG=1: the veil, the defocus and the two sprite/model alpha curves of every frame, so the
    // burst's and the stagger's timing can be read from the log.
    if (getenv("REG2_3D_VEILDBG"))
    {
        LogLine("[veildbg] f %d tpp %d swoop %.4f dir %d veil %.4f blur %.4f spr %.4f model %.4f\n", sFrameCounter,
                sView3DOn == 1 ? 1 : 0, sSwoop, sSwoopDir, ViewTransitionVeil(), ViewTransitionBlur(),
                ViewTransitionSpriteFade(), ViewTransitionModelBlend());
    }
    // REG2_3D_INPUTDBG: what the game sees of the keys, which is where "A steers right" has to be settled.
    if (getenv("REG2_3D_INPUTDBG") && gGame_0x40 && gGame_0x40->mDrawPlayer)
    {
        Player* pDbg = gGame_0x40->mDrawPlayer;
        static int sLast;
        const int bits = (pDbg->mNowForwardPressed ? 1 : 0) | (pDbg->mNowDownPressed ? 2 : 0) |
                         (pDbg->mNowLeftPressed ? 4 : 0) | (pDbg->mNowRightPressed ? 8 : 0);
        if (bits != sLast || (sFramesDrawn % 60) == 0)
        {
            sLast = bits;
            LogLine("[input] forward %d back %d left %d right %d\n", (bits & 1) ? 1 : 0, (bits & 2) ? 1 : 0,
                    (bits & 4) ? 1 : 0, (bits & 8) ? 1 : 0);
        }
    }
    if (!sScriptParsed)
    {
        ParseScript();
    }
    if (!sTried)
    {
        sTried = true;
        Load(".");
        // The test build: sprites stand in for the models. REG2_3D_SPRITES switches it on in any build.
        if (getenv("REG2_3D_SPRITES") || getenv("REG2_3D_TOPDOWN3D"))
        {
            PortModels3DDraw::SetSpritesInsteadOfModels(true);
        }
        PortModels3DDraw::SetSpriteLoader(LoadSpritePixels);
        if (const char* pDump = getenv("REG2_3D_DUMPATLAS"))
        {
            DumpAtlases(pDump);
        }
        if (const char* pCars = getenv("REG2_3D_CARDBG"))
        {
            DumpCarInfo(pCars);
        }
        LogLine("[render3d] reG2-3D build %s %s\n", __DATE__, __TIME__);
        // The keys the game itself will read for driving, so "A turns right" can be settled from the log rather than
        // by guessing: 0 forward, 1 back, 2 left, 3 right (DirectInput codes: 0xC8 up, 0xCB left...).
        LogLine("[render3d] drive keys: forward 0x%02X back 0x%02X left 0x%02X right 0x%02X\n",
                static_cast<unsigned>(port_ControlKey(0)), static_cast<unsigned>(port_ControlKey(1)),
                static_cast<unsigned>(port_ControlKey(2)), static_cast<unsigned>(port_ControlKey(3)));
        LogLine("[render3d] drive alt keys: forward 0x%02X back 0x%02X left 0x%02X right 0x%02X\n",
                static_cast<unsigned>(port_AltControlKey(0)), static_cast<unsigned>(port_AltControlKey(1)),
                static_cast<unsigned>(port_AltControlKey(2)), static_cast<unsigned>(port_AltControlKey(3)));

    }
    if ((!sTppOn && !sTopDown3D) || !gGame_0x40)
    {
        // The sprites the game has already drawn this frame were hidden for a view that is no longer on: the next
        // frame must not start with this one's instances. The spawn/despawn fades belong to the 3D view as well.
        PortModels3DDraw::Clear();
        PortModels3DDraw::ResetModelFades();
        ResetAimedCar();
        AdvanceScript(false);
        DriveTopDownAudit();
        // REG2_3D_CAMDBG=1: the game's own top-down camera, once a second — the numbers the 3D view's top-down pose
        // is read from (CurrentTopDownPose).
        if (getenv("REG2_3D_CAMDBG") && gViewCamera)
        {
            static int sCamCount;
            if ((sCamCount++ % 60) == 0)
            {
                fprintf(stderr, "[camdbg] 2d cam %.3f %.3f z %.3f scale %.3f screen %dx%d\n",
                        gViewCamera->mCurPos.mX.ToFloat(), gViewCamera->mCurPos.mY.ToFloat(),
                        gViewCamera->mCurPos.mZ.ToFloat(), gViewCamera->mScreenScale.x.ToFloat(),
                        gViewCamera->mScreenPxWidth, gViewCamera->mScreenPxHeight);
            }
        }
        return;
    }
    Player* pPlayer = gGame_0x40->mDrawPlayer;
    Ped* pPed = pPlayer ? pPlayer->GetCameraModePed() : nullptr;
    Sprite* pSprite = pPed ? pPed->GetSprite() : nullptr;
    if (!pSprite)
    {
        PortModels3DDraw::Clear();
        PortModels3DDraw::ResetModelFades();
        ResetAimedCar();
        AdvanceScript(false);
        return;
    }
    if (sScripted)
    {
        ApplyWaypoint(pPed);
    }
    // REG2_3D_WARP=<x>,<y>: put the player at a cell once and then let the real game loop run from there (unlike
    // the self-test, which pins the waypoint every frame), so traffic, engine states and headlights behave as in
    // normal play.
    if (const char* pWarp = getenv("REG2_3D_WARP"))
    {
        static bool sWarped;
        if (!sWarped && pSprite)
        {
            float wx = 0.0f, wy = 0.0f;
            if (sscanf(pWarp, "%f,%f", &wx, &wy) == 2)
            {
                sWarped = true;
                pSprite->set_xyz_lazy(Fix16(wx), Fix16(wy), Fix16(2.0f));
                if (gViewCamera)
                {
                    const Fix16 fx(wx), fy(wy);
                    gViewCamera->mCurPos.mX = fx;
                    gViewCamera->mCurPos.mY = fy;
                    gViewCamera->mPrevPos.mX = fx;
                    gViewCamera->mPrevPos.mY = fy;
                    gViewCamera->mTargetPos.mX = fx;
                    gViewCamera->mTargetPos.mY = fy;
                    gViewCamera->mPendingTargetPos.mX = fx;
                    gViewCamera->mPendingTargetPos.mY = fy;
                }
            }
        }
    }
    // Test harness for the on-foot weapons (pure input, the game does the rest): REG2_3D_GIVEWEAPON=<weapon type>[,<type>...]
    // hands the player those weapons with ammo (the last one held); REG2_3D_FIRETEST=<frame on>:<frame off> holds the attack key between
    // those frames (for molotov/grenade the release throws it); REG2_3D_WPNTEST=1 logs the weapon state every other
    // frame so the animation the 3D view is handed can be compared with the game's own.
    {
        static int sTestFrame;
        if (const char* pGive = getenv("REG2_3D_GIVEWEAPON"))
        {
            static bool sGiven;
            if (!sGiven && sTestFrame >= 2 && pPlayer)
            {
                sGiven = true;
                for (const char* pKind = pGive; pKind && *pKind;)
                {
                    const int kind = atoi(pKind);
                    const bool added = pPlayer->AddWeaponWithAmmo(kind, 255);
                    if (kind >= 0 && kind < 28 && pPlayer->mWeapons[kind])
                    {
                        pPlayer->mCurrWeaponIdx = kind;
                    }
                    LogLine("[wpntest] give weapon %d: added %d, weapon %p\n", kind, added ? 1 : 0,
                            kind >= 0 && kind < 28 ? (void*)pPlayer->mWeapons[kind] : nullptr);
                    pKind = strchr(pKind, ',');
                    if (pKind)
                    {
                        pKind++;
                    }
                }
            }
        }
        if (const char* pFire = getenv("REG2_3D_FIRETEST"))
        {
            int on = 0, off = 1;
            if (sscanf(pFire, "%d:%d", &on, &off) >= 1)
            {
                if (sTestFrame == on)
                {
                    port_PushKey(0x1D, true); // DIK_LCONTROL: attack
                }
                if (sTestFrame == off)
                {
                    port_PushKey(0x1D, false);
                }
            }
        }
        if (const char* pGore = getenv("REG2_3D_TESTGORE"))
        {
            // REG2_3D_TESTGORE=<frame>:kill | <frame>:pool - kills the nearest pedestrian / drops a pool of blood by
            // the player at that frame, so GORE's kept bodies and pools can be checked in a hidden run (port/src/gore.cpp).
            int on = 0;
            char what[16] = "";
            if (sscanf(pGore, "%d:%15s", &on, what) >= 1 && sTestFrame == on)
            {
                if (strcmp(what, "kill") == 0)
                {
                    PortGore::TestKillNearest();
                }
                else
                {
                    PortGore::TestSpawnPool();
                }
            }
        }
        if (const char* pJump = getenv("REG2_3D_JUMPTEST"))
        {
            int on = 0, off = 1;
            if (sscanf(pJump, "%d:%d", &on, &off) >= 1)
            {
                if (sTestFrame == on)
                {
                    port_PushKey(0x39, true); // DIK_SPACE: jump
                }
                if (sTestFrame == off)
                {
                    port_PushKey(0x39, false);
                }
            }
        }
        if (getenv("REG2_3D_WPNTEST") && pPed)
        {
            const int type = pPed->mSelectedWeapon ? pPed->mSelectedWeapon->GetWeaponType() : -1;
            if ((sTestFrame % 2) == 0 || sTestFrame < 6)
            {
                const Char* pCharState = pPed->mGameObject;
                LogLine("[wpntest] f%d weapon %d attack %d state %d anim %d frame %d reload %d throw %d top %d col %d "
                        "jumpover %d sprites %d\n",
                        sTestFrame, type, pPed->mBf21C.bAttacking ? 1 : 0,
                        pCharState ? pCharState->GetCharState() : -1, pCharState ? pCharState->mAnimationState : -1,
                        pCharState ? (int)pCharState->mAnimationFrame : -1,
                        pPed->mSelectedWeapon ? pPed->mSelectedWeapon->mReloadTimer : -1,
                        pPed->mPlayer ? pPed->mPlayer->GetThrowCharge() : -1,
                        pCharState ? (pCharState->mForceTopLayer ? 1 : 0) : -1,
                        pCharState ? (int)pCharState->mCollidedEntityType : -1,
                        pCharState ? (int)pCharState->mJumpOverTimer : -1, PortModels3DDraw::Count());
            }
        }
        sTestFrame++;
    }
    if (!sAngleSet)
    {
        sAngleSet = true;
        if (const char* pPitch = getenv("REG2_3D_PITCH"))
        {
            sPitch = static_cast<float>(atof(pPitch));
        }
        if (const char* pDistance = getenv("REG2_3D_CAMDIST"))
        {
            sDistance = static_cast<float>(atof(pDistance));
        }
        const char* pYaw = getenv("REG2_3D_YAW");
        sYaw = pYaw ? static_cast<float>(atof(pYaw)) : ToF(pSprite->mRotation.rValue) * kAng16ToRadians;

    }
    // REG2_3D_API: a script's own yaw, pitch and distance, over the mouse and over the environment. Applied here,
    // after both, so the frame the script asked for is the frame it gets.
    if (sApiCamera)
    {
        sYaw = sApiYaw;
        sPitch = sApiPitch;
        sDistance = sApiDistance;
    }
    // The test view is a locked camera: straight above the character, north up, and the mouse has nothing to turn.
    // Turn 355: the top-down view takes the same pose, from the game's own camera (sTopDown3D, both back-ends).
    const bool topDownAuditEnv = getenv("REG2_3D_TOPDOWN3D") != nullptr;
    const bool topDown3D = topDownAuditEnv || sTopDown3D;
    sTopDownGamePose = false;
    if (topDown3D)
    {
        if (topDownAuditEnv)
        {
            // REG2_3D_TOPDOWNDIST: the camera exactly over the character, looking straight down from that many cells —
            // the old audit camera, the game's lens left at the 3D one. Without it the audit view borrows the game's
            // own top-down camera outright (CurrentTopDownPose: its height and its focal), so the 2D and 3D pictures
            // of the same cells are the same picture (turn 294).
            const char* pDownDist = getenv("REG2_3D_TOPDOWNDIST");
            sPitch = pDownDist ? -1.5707963f : -1.42f;
            sDistance = pDownDist ? static_cast<float>(atof(pDownDist)) : 7.5f;
            // The angle that shows the map the way the 2D frame does (north up, +x right): see kTopDownYaw. The old 0
            // was north up only for the exactly vertical pose — the tilted audit camera drew it turned 180 degrees.
            sYaw = kTopDownYaw;
            sTopDownAudit = pDownDist != nullptr;
            sTopDownGamePose = pDownDist == nullptr;
            if (sTopDownGamePose)
            {
                sPitch = kTopDownPitch;
                sTopDownAudit = true;
            }
        }
        else
        {
            // Turn 356: the Vulkan top-down view borrows the game's 2D camera below (sTopDownGamePose), but leaves
            // the 3D view's own camera state (sYaw, sPitch, sDistance) alone: the audit branch above overwrote them
            // and switching back to the 3D view kept its camera at pitch -90 and 7.5 cells out instead of returning
            // to where the player had it.
            sTopDownGamePose = true;
            sTopDownAudit = true;
        }
    }
    else
    {
        // Turn 359: the audit/top-down lock has to end with the top-down view. Left set, the 3D camera never snapped
        // its yaw again (yawGap > 2.6 was skipped) and never checked the walls (BuildCamera's NOCAMCOLLIDE branch):
        // after one trip through the Vulkan top-down view the 3D camera stayed partly in the old mode.
        sTopDownAudit = false;
        PollMouse(port_MainSDLWindow());
    }

    GLRenderer* pRenderer = PortPass3D::Renderer();
    if (!pRenderer || !PortPass3D::Ensure(pRenderer))
    {
        AdvanceScript(false);
        return;
    }
    const GLFuncs& gl = PortPass3D::Funcs();

    BakeWorld();
    PortWorldBake::RefreshWaterTextures();
    if (!PortWorld3D::HasGeometry())
    {
        AdvanceScript(false);
        return;
    }

    // Behind the wheel the camera follows the car's own heading. Without it the camera keeps whatever yaw the mouse
    // left it at, so the moment the car faces a different way than the view the same key turns it the other way on
    // screen: that is the "steering is inverted" the player kept reporting, and it is a camera problem, not an input
    // one. The heading comes from the car sprite's own angle, the same number the model is drawn with, so the view is
    // behind the car's nose whatever it is doing — reversing included.
    sChasing = false;
    sInTank = pPed && pPed->get_car() && pPed->get_car()->IsTank();
    // Turn 664: a closer vehicle boom — 2.2 (was 2.5) in a car and 2.7 (was 3.0) in a tank, so the car fills more of
    // the frame in normal driving.
    sDistanceScale = sInTank ? 2.7f : (pPed && pPed->get_car() ? 2.2f : 1.0f);
    // REG2_3D_DISTSCALE: a scripted run picks the boom length straight away, so the vehicle-length boom can be
    // swept against walls without getting into a car first.
    if (const char* pDistScale = getenv("REG2_3D_DISTSCALE"))
    {
        sDistanceScale = static_cast<float>(atof(pDistScale));
    }
    if (Car* pCarChase = pPed->get_car(); pCarChase && getenv("REG2_3D_NOCHASE") == NULL && PortSettings::FollowCamera())
    {
        if (!topDown3D && pCarChase->mCarSprite)
        {
            sChasing = true;
            // Turn 625: the car's own roof above the road and its body at the bonnet point, for the bonnet view.
            const int carModel = PortModels3D::FindCar(pCarChase->mCarInfoIdx);
            sChaseTop = ModelTopHeight(carModel, kCarScale, 0.50f);
            sBonnetTop = BonnetTopHeight(carModel);
            const float heading = ToF(pCarChase->mCarSprite->mRotation.rValue) * kAng16ToRadians;
            // How fast the car is going: the game's own velocity against the car's top speed. Measuring the sprite's
            // frame to frame move instead made the camera extras follow the frame time rather than the car: the
            // look-ahead aim (and the boom at speed) jumped back and forth every frame the frame time changed.
            float targetSpeed = 0.0f;
            if (const Fix16 maxSpeed = pCarChase->GetMaxSpeed(); maxSpeed.mValue > 0)
            {
                const float share = pCarChase->GetVelocity().ToFloat() / maxSpeed.ToFloat();
                targetSpeed = share < 0.0f ? 0.0f : (share > 1.0f ? 1.0f : share);
            }
            const float speedK = 1.0f - expf(-sWalkDt / kChaseSpeedTau);
            sChaseSpeed += (targetSpeed - sChaseSpeed) * speedK;
            // The orbit the mouse left is allowed while parked and swings back behind the car once it is actually
            // driving (the same 30 Hz rate at any frame rate).
            sOrbit *= expf(-(0.004f + 0.030f * sChaseSpeed) * 30.0f * sWalkDt);
            if (sOrbit > 3.14159265f || sOrbit < -3.14159265f)
            {
                sOrbit = 0.0f;
            }
            const float target = heading + sOrbit;
            float diff = target - sYaw;
            while (diff > 3.14159265f)
            {
                diff -= 6.28318531f;
            }
            while (diff < -3.14159265f)
            {
                diff += 6.28318531f;
            }
            sYaw += diff * (1.0f - expf(-sWalkDt / kChaseFollowTau));
        }
        else
        {
            // reG2-3D (docs-3d/PLAN-GTA2-RECOMPILED.md): no speed for the camera extras in the top-down view
            sChaseSpeed = 0.0f;
        }
    }
    else
    {
        // reG2-3D (docs-3d/PLAN-GTA2-RECOMPILED.md): no car, no speed for the camera extras
        sChaseSpeed = 0.0f;
        // Out of the car the view is the player's own while he stands: the mouse turns it all the way round him and
        // — because the 3D aim only turns the body while he is attacking (twin_stick.cpp, Aim) — the body keeps its
        // facing, so the character can be looked at from the front. The moment he walks the view swings back behind
        // his shoulders, the way the follow camera of the third-person games this view is modelled on does: the
        // angle between the view and his own facing is closed at a rate that grows with his speed, and a body that
        // teleported (a respawn, the scripted test) is not a step to chase.
        sOrbit = 0.0f;
        // On foot the view belongs to the mouse and the body turns to face it (twin_stick.cpp), so the view no
        // longer swings after the character's heading: that follow is what turned A and D into camera rotation
        // instead of strafing.
    }
    // REG2_3D_WALKTEST=1: hold the forward key and log, every ten frames, the camera's yaw against the body's own
    // facing — the two numbers the follow camera is supposed to bring together while he walks.
    if (getenv("REG2_3D_WALKTEST"))
    {
        static int sWalkFrame;
        const int frame = sWalkFrame++;
        if (frame == 10)
        {
            port_PushKey(0xC8, true); // DIK_UP
        }
        if (frame == 60)
        {
            port_PushKey(0xCB, true); // DIK_LEFT: turn while walking
        }
        if (frame == 120)
        {
            port_PushKey(0xCB, false);
        }
        if (frame % 10 == 0 && pPed && pPed->GetSprite())
        {
            const float body = ToF(pPed->GetSprite()->mRotation.rValue) * kAng16ToRadians;
            LogLine("[walktest] frame %d yaw %.3f body %.3f diff %.3f follow %d pos %.2f %.2f\n", frame, sYaw, body,
                    body - sYaw, PortSettings::FollowCamera() ? 1 : 0, ToF(pPed->GetSprite()->mXy.x),
                    ToF(pPed->GetSprite()->mXy.y));
        }
    }
    // REG2_3D_STRAFETEST=1: hold only the left key, then only the back key, and log the camera's yaw against the
    // body's own facing and the position — A and D must side-step and S backpedal without turning the view or body.
    if (getenv("REG2_3D_STRAFETEST"))
    {
        static int sStrafeFrame;
        const int frame = sStrafeFrame++;
        if (frame == 10)
        {
            port_PushKey(0xCB, true); // DIK_LEFT: strafe left
        }
        if (frame == 70)
        {
            port_PushKey(0xCB, false);
            port_PushKey(0xD0, true); // DIK_DOWN: backpedal
        }
        if (frame == 130)
        {
            port_PushKey(0xD0, false);
        }
        if (frame % 10 == 0 && pPed && pPed->GetSprite())
        {
            const float body = ToF(pPed->GetSprite()->mRotation.rValue) * kAng16ToRadians;
            LogLine("[strafe] frame %d yaw %.3f body %.3f pos %.2f %.2f\n", frame, sYaw, body,
                    ToF(pPed->GetSprite()->mXy.x), ToF(pPed->GetSprite()->mXy.y));
        }
    }
    // REG2_3D_ENTERTEST=1: tap the enter/exit key every second and log whether the player got into a car. The
    // headless run never boards one by itself, and "the game freezes when boarding" needs the car path exercised.
    if (getenv("REG2_3D_ENTERTEST"))
    {
        static int sEnterFrame;
        static int sEnterHold;
        const int f = sEnterFrame++;
        const bool inCarNow = pPed && pPed->get_car() != nullptr;
        if ((f % 45) == 5)
        {
            port_PushKey(0x1C, true); // DIK_RETURN, the enter/exit binding
            sEnterHold = 6;
        }
        if (sEnterHold > 0 && --sEnterHold == 0)
        {
            port_PushKey(0x1C, false);
        }
        if ((f % 45) == 0)
        {
            LogLine("[entertest] frame %d inCar %d\n", f, inCarNow ? 1 : 0);
        }
    }
    // REG2_3D_STEERTEST: press forward, then forward and left, and log which way the car actually turns against the
    // camera's own right vector. "Steering is inverted" is a claim about what the screen shows, so it is measured
    // the same way the player sees it: a turn toward camera-right after pressing left is an inverted steer.
    if (getenv("REG2_3D_STEERTEST"))
    {
        static int sFrame = 0;
        static float sYawBefore = 0.0f;
        static bool sWasTurning = false;
        const bool inCar = pPed->get_car() != nullptr;
        const int phase = sFrame < 60 ? 0 : (sFrame < 130 ? 1 : (sFrame < 200 ? 2 : 3));
        if (getenv("REG2_3D_STEERPROBE") && sFrame % 60 == 0)
        {
            LogLine("[steerprobe] frame %d inCar %d yaw %.3f\n", sFrame, inCar ? 1 : 0,
                    ToF(pSprite->mRotation.rValue) * kAng16ToRadians);
        }
        if (sFrame == 60)
        {
            port_PushKey(0xC8, true);  // DIK_UP
        }
        if (sFrame == 130)
        {
            port_PushKey(0xCB, true);  // DIK_LEFT
            sYawBefore = ToF(pSprite->mRotation.rValue) * kAng16ToRadians;
        }
        if (sFrame == 200)
        {
            port_PushKey(0xCB, false);
            port_PushKey(0xC8, false);
        }
        if (sFrame > 130 && sFrame % 10 == 0 && sFrame <= 200)
        {
            const float now = ToF(pSprite->mRotation.rValue) * kAng16ToRadians;
            float delta = now - sYawBefore;
            while (delta > 3.14159265f)
            {
                delta -= 6.28318531f;
            }
            while (delta < -3.14159265f)
            {
                delta += 6.28318531f;
            }
            LogLine("[steertest] frame %d phase %d inCar %d: yaw %.3f -> %.3f (delta %+.4f rad), pressed %s\n", sFrame,
                    phase, inCar ? 1 : 0, sYawBefore, now, delta, sFrame >= 130 ? "forward+LEFT" : "forward");
            sWasTurning = true;
        }
        (void)sWasTurning;
        sFrame++;
    }
    PortPass3D::Vec3 focus = {ToF(pSprite->mXy.x), ToF(pSprite->mXy.y), FollowedZ(pSprite) + kFocusHeight};
    // Over the roof of a truck or a bus, whose back would hide the road, and over the tank's turret.
    const int vehicle = pPed->get_car() ? PortModels3D::FindCar(pPed->get_car()->mCarInfoIdx) : -1;
    const float overRoof = vehicle >= 0 ? ModelTopHeight(vehicle, 1.0f, 0.0f) + 0.08f - kFocusHeight : 0.0f;
    // Not through the deck of a low bridge.
    const gmp_block_info* pBlock = BlockOrNull(static_cast<int>(floorf(focus.mX)), static_cast<int>(floorf(focus.mY)),
                                               static_cast<int>(floorf(focus.mZ)));
    const bool deck = IsSolidBlock(pBlock) && !IS_GRADIENT_SLOPE(pBlock->mSlopeType);
    sFocusLift = deck ? 0.0f : sInTank ? kTankFocusLift : fmaxf(overRoof, 0.0f);
    focus.mZ += sFocusLift;
    // REG2_3D_CAMAT=x,y,z: the camera looks at a cell instead of the player, so a cell the telemetry named (a wall
    // with no geometry, a model) can be looked at without walking there.
    if (const char* pCamAt = getenv("REG2_3D_CAMAT"))
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        if (sscanf(pCamAt, "%f,%f,%f", &x, &y, &z) == 3)
        {
            focus.mX = x + 0.5f;
            focus.mY = y + 0.5f;
            focus.mZ = z + 0.5f;
        }
    }
    sFocus[0] = focus.mX;
    sFocus[1] = focus.mY;
    sFocus[2] = focus.mZ;
    sFocusValid = true;
    // The view change faces the camera the way the player's sprite is turned: the same angle the body and the car
    // model are drawn with, so the third-person view starts behind his back whichever way he looks when V is pressed.
    if (sSnapYaw)
    {
        sSnapYaw = false;
        sYaw = ToF(pSprite->mRotation.rValue) * kAng16ToRadians;
        sOrbit = 0.0f;
        LogLine("[render3d] view: camera yaw %.3f, the player's own facing\n", sYaw);
    }
    PortPass3D::Camera camera;
    BuildCamera(focus, &camera, 16.0f / 9.0f);
    if (sTopDownGamePose)
    {
        // Turn 294: the audit's 3D top-down frame drawn from the game's own camera — its height above the ground
        // and its focal — so the crop the audit compares against the 2D frame is the same picture, wall lean and all.
        const TopDownPose top = CurrentTopDownPose();
        const float d = top.mHeight - focus.mZ > 0.5f ? top.mHeight - focus.mZ : 0.5f;
        const PortPass3D::Vec3 f = CameraForward(kTopDownYaw, kTopDownPitch);
        camera.mEye = {focus.mX - f.mX * d, focus.mY - f.mY * d, focus.mZ - f.mZ * d};
        BuildCameraBasis(kTopDownYaw, kTopDownPitch, &camera);
        camera.mTanHalfFov = top.mTanHalfFov;
        if (sTopDown3D)
        {
            // Turn 355: the real 2D view puts the eye where the game's own camera is (it follows and leads the
            // player, and stops at the map edge — focus is only the player) and uses the screen's own aspect; the
            // game's 2D projection is the pinhole camera CurrentTopDownPose describes, north up, +x right.
            if (gViewCamera && gViewCamera->mScreenPxWidth > 0 && gViewCamera->mScreenPxHeight > 0)
            {
                camera.mEye = {gViewCamera->mCurPos.mX.ToFloat(), gViewCamera->mCurPos.mY.ToFloat(), top.mHeight};
                camera.mAspect = static_cast<float>(gViewCamera->mScreenPxWidth) /
                                 static_cast<float>(gViewCamera->mScreenPxHeight);
            }
            camera.mValid = true;
        }
    }
    // Only while the view really is the 3D one: the top-down frame after a finished climb keeps sSwoop at 0, and
    // the top-down camera pose above is the one that frame wants (the dive's own t = 0 pose is the same pose, but
    // the top-down 3D view has its own eye, lens and aspect set above).
    if (sSwoop < 1.0f && sTppOn)
    {
        SwoopCamera(focus, &camera, sSwoop, CurrentTopDownPose());
    }
    // REG2_3D_SWOOPDBG=1: the camera of every frame, so the view change can be read frame by frame instead of only
    // seen — where the eye is, where it looks and how far the swoop clock has run.
    if (getenv("REG2_3D_SWOOPDBG"))
    {
        LogLine("[swoopdbg] f %d tpp %d swoop %.4f dir %d yaw %.4f pitch %.4f eye %.4f %.4f %.4f fwd %.4f %.4f %.4f "
                "focus %.4f %.4f %.4f\n",
                sFrameCounter, sView3DOn == 1 ? 1 : 0, sSwoop, sSwoopDir, sYaw, sPitch, camera.mEye.mX, camera.mEye.mY,
                camera.mEye.mZ, camera.mFwd.mX, camera.mFwd.mY, camera.mFwd.mZ, focus.mX, focus.mY, focus.mZ);
    }
    PortPass3D::SetCamera(camera);
    ResolveAimedCar(camera);
    // reG2-3D (docs-3d/PLAN-GTA2-RECOMPILED.md): WEATHER's fog wisps around the view and the pass's fog from the weather
    PortWeather::Add3D(&camera.mEye.mX, &camera.mFwd.mX, &focus.mX, camera.mTanHalfFov, camera.mAspect);
    // The game draws the sprites only inside its own view; the 3D view sees much further, so a street lamp's post and
    // glow turned up only when the sprite layer reached them — the "lights pop in" of a night street. Objects the game
    // has already shaped are drawn here as their own sprite billboards within reach. Nothing is allocated for them:
    // the shape comes from the game's own pool, which is finite and belongs to it.
    if (!sTopDown3D && gObject_2C_Pool && gTextureCache_15D8)
    {
        const float reach = 46.0f;
        for (Object* pObject = gObject_2C_Pool->GetFirstUsed(); pObject; pObject = pObject->mpNext)
        {
            Sprite* pS = pObject->mSprite;
            if (!pS || !pS->mpVisualShape)
            {
                continue;
            }
            // The modelled static props (traffic lights, phones, shrubs, the crusher...) are drawn as their 3D models
            // from the whole pool by AddStaticObjectModels; a billboard card here would sit on the model.
            if (pObject->mDefinition && StaticPropModel(pObject->mDefinition->mObjectIdx, nullptr) >= 0)
            {
                continue;
            }
            bool seen = false;
            for (size_t i = 0; i < sSpritesSeen.size(); i++)
            {
                if (sSpritesSeen[i] == pS)
                {
                    seen = true;
                    break;
                }
            }
            if (seen)
            {
                continue;
            }
            const float dx = ToF(pS->mXy.x) - focus.mX;
            const float dy = ToF(pS->mXy.y) - focus.mY;
            if (dx * dx + dy * dy > reach * reach)
            {
                continue;
            }
            const STexture* pTex = gTextureCache_15D8->GetSpriteTexture(pS->mSpriteTypeEnum, pS->mTypeSpriteIdx,
                                                                       pS->mPaletteType, pS->mRemap);
            if (!pTex)
            {
                continue;
            }
            if (sDupDbg && pS->mSpriteTypeEnum == sprite_types_enum::car_2 && DupLogFirstTime(pS))
            {
                // A car sprite the model pass did not see (HideSprite never got it): drawn here as a card, which
                // beside its own model is a second copy of the car. Should stay quiet.
                LogLine("[dupdbg] object-pool billboard for a car sprite %p at %.2f %.2f z %.2f\n",
                        static_cast<void*>(pS), ToF(pS->mXy.x), ToF(pS->mXy.y), SpriteZ(pS));
            }
            PortModels3DDraw::AddSprite(pTex, ToF(pS->mXy.x), ToF(pS->mXy.y), SpriteZ(pS),
                                        ToF(pS->mpVisualShape->mWidth), ToF(pS->mpVisualShape->mHeight),
                                        ToF(pS->mRotation.rValue) * kAng16ToRadians, pS->CastsShadow());
        }
    }
    sSpritesSeen.clear();
    if (!sTopDown3D)
    {
        // The top-down view keeps the game's own (2D) sound listener: the camera above the character would put the
        // ear nine cells in the air.
        UpdateSound3DMode(true);
        UpdateSoundListener(camera, pPed);
    }
    {
        static bool sCamLogged;
        if (!sCamLogged)
        {
            sCamLogged = true;
            LogLine("[render3d] cam: eye %.2f %.2f %.2f focus %.2f %.2f %.2f fwd %.2f %.2f %.2f dist %.2f pitch "
                    "%.2f\n",
                    camera.mEye.mX, camera.mEye.mY, camera.mEye.mZ, focus.mX, focus.mY, focus.mZ, camera.mFwd.mX,
                    camera.mFwd.mY, camera.mFwd.mZ, sDistance, sPitch);
        }
        if (const char* pCamDbg = getenv("REG2_3D_CAMDBG"))
        {
            static int sCamDbg;
            // 1: every 15th frame; 2: every frame (for a jump measured frame to frame, not only per 15).
            const int every = atoi(pCamDbg) >= 2 ? 1 : 15;
            if ((sCamDbg++ % every) == 0)
            {
                const float fz = camera.mFwd.mZ > 1.0f ? 1.0f : (camera.mFwd.mZ < -1.0f ? -1.0f : camera.mFwd.mZ);
                LogLine("[camdbg] f %d yaw %.4f pitch %.4f view %.4f yawfit %.4f distance %.3f wanted %.2f eye "
                        "%.3f %.3f %.3f focus %.3f %.3f %.3f bonnet %.2f headroom %.2f\n",
                        sFrameCounter, sViewYaw, asinf(fz), sViewPitch, sYawFit, sCameraDistanceNow,
                        sDistance * sDistanceScale, camera.mEye.mX, camera.mEye.mY, camera.mEye.mZ, focus.mX,
                        focus.mY, focus.mZ, sBonnet, CeilingHeadroom(focus));
            }
        }
    }

    {
        static bool sDumped = false;
        if (!sDumped && getenv("REG2_3D_SUNDBG"))
        {
            sDumped = true;
            DumpSunCycle();
        }
    }
    UpdateLighting(focus);
    const PortDayNight::LevelLighting& levelLight = sLevelLight;

    // The character's facing is the game's own business: the aim hook (PortTwinStick) points it along the camera, so
    // the body turns at the game's own speed instead of being snapped to the mouse.

    // The bodies and the vehicles were registered by the sprite hook while the game drew its own layer this frame.
    if (!PortModels3DDraw::Ensure(gl) && !PortModels3DDraw::SpritesInsteadOfModels() && !sReportedModelFailure)
    {
        sReportedModelFailure = true;
        LogLine("[render3d] models program failed to build: the sprites stay (shader error above)\n");
    }
    {
        static bool sDumped;
        if (!sDumped && getenv("REG2_3D_POOLDBG"))
        {
            sDumped = true;
            DumpObjectPool();
        }
        if (!sDumped && getenv("REG2_3D_DEFDBG"))
        {
            DumpObjectDefinitions();
        }
    }
    // REG2_3D_TESTBUSH=1: puts one bush object of the game's own kind in front of the camera, so the model hook can
    // be checked in a level that has no bushes of its own (this district has none in the object pool at all).
    if (getenv("REG2_3D_TESTBUSH"))
    {
        static bool sSpawned;
        if (!sSpawned && gObject_5C && gMap_0x370)
        {
            sSpawned = true;
            const float x = focus.mX + camera.mFwd.mX * 1.8f;
            const float y = focus.mY + camera.mFwd.mY * 1.8f;
            const Fix16 fz = gMap_0x370->FindGroundZForCoord(Fix16(x), Fix16(y));
            Object* pBush = gObject_5C->NewPhysicsObj(objects::bush_11, Fix16(x), Fix16(y), fz, Ang16(0));
            LogLine("[render3d] test bush: %s at %.2f %.2f z %.2f\n", pBush ? "spawned" : "refused", x, y, ToF(fz));
        }
    }
    // REG2_3D_TESTCRANE=<angle> | <x>,<y>[,<angle>]: puts one of the game's own dock cranes in the level, so the crane
    // models can be checked where the script has not created one (a district whose crane has not been set up yet).
    // The angle swings the jib, exactly as the script's crane does when it moves a car; a cell puts the crane there
    // instead of beside the player.
    if (const char* pTestCrane = getenv("REG2_3D_TESTCRANE"))
    {
        static bool sSpawnedCrane;
        if (!sSpawnedCrane && gCranePool_D9C && gMap_0x370 && gObject_5C)
        {
            sSpawnedCrane = true;
            float cx = focus.mX + camera.mRight.mX * 5.0f + camera.mFwd.mX * 1.0f;
            float cy = focus.mY + camera.mRight.mY * 5.0f + camera.mFwd.mY * 1.0f;
            float deg = static_cast<float>(atof(pTestCrane));
            if (strchr(pTestCrane, ',') != nullptr)
            {
                deg = 0.0f;
                if (sscanf(pTestCrane, "%f , %f , %f", &cx, &cy, &deg) < 2)
                {
                    cx = focus.mX + camera.mRight.mX * 5.0f + camera.mFwd.mX * 1.0f;
                    cy = focus.mY + camera.mRight.mY * 5.0f + camera.mFwd.mY * 1.0f;
                }
            }
            Crane* pCrane = gCranePool_D9C->NewCrane(Fix16(cx), Fix16(cy));
            if (pCrane)
            {
                const Ang16 angle(static_cast<s16>(deg * 65536.0f / 360.0f));
                pCrane->mCraneAngle = Ang16::Ang16_to_Fix16(angle);
                pCrane->mCraneAngleTarget = pCrane->mCraneAngle;
                // The crane's own service swings an idle crane back to its home angle: hold the jib where the test put
                // it, so a jib angle can be checked by running the game twice.
                pCrane->mHomeAngle = pCrane->mCraneAngle;
                pCrane->mHookRadius = Crane::kHomeHookRadius;
                pCrane->mHookRadiusTarget = pCrane->mHookRadius;
                pCrane->UpdateCraneSprites();
                LogLine("[render3d] test crane: spawned at %.1f %.1f, jib %.0f deg\n", cx, cy, deg);
                if (getenv("REG2_3D_CRANEDBG"))
                {
                    Object* parts[11] = {pCrane->mRotorObj, pCrane->mPartObj0, pCrane->mPartObj1, pCrane->mPartObj2,
                                         pCrane->mPartObj3, pCrane->mPartObj4, pCrane->mPartObj5, pCrane->mPartObj6,
                                         pCrane->mPartObj7, pCrane->mPartObj8, pCrane->mCounterweightObj};
                    for (int i = 0; i < 11; i++)
                    {
                        if (!parts[i] || !parts[i]->mSprite)
                        {
                            LogLine("[cranedbg] part %d: none\n", i);
                            continue;
                        }
                        Sprite* pS = parts[i]->mSprite;
                        LogLine("[cranedbg] part %d: obj %d sprite %d at %.2f %.2f z %.2f rot %d shape %d\n", i,
                                parts[i]->mDefinition ? parts[i]->mDefinition->mObjectIdx : -1,
                                static_cast<int>(pS->mTypeSpriteIdx), ToF(pS->mXy.x), ToF(pS->mXy.y), ToF(pS->mZpos),
                                static_cast<int>(pS->mRotation.rValue), pS->mpVisualShape ? 1 : 0);
                    }
                    LogLine("[cranedbg] angle %.3f hook %.2f %.2f z %.2f; base %.2f %.2f z %.2f\n",
                            pCrane->mCraneAngle.ToFloat(),
                            pCrane->mHookObj && pCrane->mHookObj->mSprite ? ToF(pCrane->mHookObj->mSprite->mXy.x) : -1.f,
                            pCrane->mHookObj && pCrane->mHookObj->mSprite ? ToF(pCrane->mHookObj->mSprite->mXy.y) : -1.f,
                            pCrane->mHookObj && pCrane->mHookObj->mSprite ? ToF(pCrane->mHookObj->mSprite->mZpos) : -1.f,
                            pCrane->mCraneBaseObj && pCrane->mCraneBaseObj->mSprite
                                ? ToF(pCrane->mCraneBaseObj->mSprite->mXy.x)
                                : -1.f,
                            pCrane->mCraneBaseObj && pCrane->mCraneBaseObj->mSprite
                                ? ToF(pCrane->mCraneBaseObj->mSprite->mXy.y)
                                : -1.f,
                            pCrane->mCraneBaseObj && pCrane->mCraneBaseObj->mSprite
                                ? ToF(pCrane->mCraneBaseObj->mSprite->mZpos)
                                : -1.f);
                }
            }
            else
            {
                LogLine("[render3d] test crane: refused\n");
            }
        }
    }
    // REG2_3D_TESTPHONE=1: puts one idle phone booth object of the game's own kind in front of the camera, so the
    // model and its handset glow can be checked where no phone of the level is near (blue_phone_not_ringing_163).
    if (getenv("REG2_3D_TESTPHONE"))
    {
        static bool sSpawnedPhone;
        if (!sSpawnedPhone && gObject_5C && gMap_0x370)
        {
            sSpawnedPhone = true;
            const float x = focus.mX + camera.mFwd.mX * 1.8f;
            const float y = focus.mY + camera.mFwd.mY * 1.8f;
            const Fix16 fz = gMap_0x370->FindGroundZForCoord(Fix16(x), Fix16(y));
            Object* pPhone =
                gObject_5C->NewPhysicsObj(objects::blue_phone_not_ringing_163, Fix16(x), Fix16(y), fz, Ang16(0));
            LogLine("[render3d] test phone: %s at %.2f %.2f z %.2f\n", pPhone ? "spawned" : "refused", x, y,
                    ToF(fz));
        }
    }
    // REG2_3D_TESTOBJ=<idx>[,<idx>...]: puts those game objects in a row in front of the camera, so a prop model
    // can be checked where its own level does not have it in the pool (the crusher's pistons, the stair roadblock).
    if (const char* pTestObj = getenv("REG2_3D_TESTOBJ"))
    {
        static bool sSpawnedObj;
        if (!sSpawnedObj && gObject_5C && gMap_0x370 && *pTestObj)
        {
            sSpawnedObj = true;
            int slot = 0;
            const char* p = pTestObj;
            while (*p && slot < 8)
            {
                const int idx = atoi(p);
                while (*p && *p != ',')
                {
                    p++;
                }
                if (*p == ',')
                {
                    p++;
                }
                if (idx <= 0)
                {
                    continue;
                }
                const float off = (static_cast<float>(slot) - 0.5f) * 1.6f;
                const float x = focus.mX + camera.mFwd.mX * 2.2f + camera.mRight.mX * off;
                const float y = focus.mY + camera.mFwd.mY * 2.2f + camera.mRight.mY * off;
                const Fix16 fz = gMap_0x370->FindGroundZForCoord(Fix16(x), Fix16(y));
                Object* pObj = gObject_5C->NewPhysicsObj(idx, Fix16(x), Fix16(y), fz, Ang16(0));
                LogLine("[render3d] test obj %d: %s at %.2f %.2f z %.2f\n", idx, pObj ? "spawned" : "refused", x, y,
                        ToF(fz));
                slot++;
            }
        }
    }

    // REG2_3D_TESTNEWCAR=<x>,<y>[,<degrees>[,<carInfo>]]: spawns a game car at a cell once the camera comes near it,
    // and sets the player's own enter-car objective on it, so a car can be put on a particular spot (a ramp) and
    // driven in a hidden run; <degrees> is the facing (0 south, 90 east, 180 north, 270 west; Ang16 has 4 units a
    // degree, 1440 a circle), <carInfo> the car model (1 by default). Turn 615.
    if (const char* pNewCar = getenv("REG2_3D_TESTNEWCAR"))
    {
        static bool sSpawnedCar;
        static int sCarFrames;
        sCarFrames++;
        float x = 0.0f, y = 0.0f, deg = 0.0f;
        int carInfo = 1;
        const int got = sscanf(pNewCar, "%f,%f,%f,%d", &x, &y, &deg, &carInfo);
        // Waits for the camera to come near the spot (the run teleports the player there), so the car is not swept
        // away with the level start before anyone is there to see it.
        if (!sSpawnedCar && gCarManager_6C && gMap_0x370 && *pNewCar && got >= 2 && sCarFrames > 60 &&
            focus.mX > x - 25.0f && focus.mX < x + 25.0f && focus.mY > y - 25.0f && focus.mY < y + 25.0f)
        {
            sSpawnedCar = true;
                Ang16 ang;
                int units = static_cast<int>(deg * 4.0f + 0.5f);
                units %= 1440;
                if (units < 0)
                {
                    units += 1440;
                }
                ang.rValue = static_cast<s16>(units);
                Car* pNew = gCarManager_6C->SpawnCarAtCorrectZ(Fix16(x), Fix16(y), ang, carInfo);
                LogLine("[newcar] %s car info %d at %.2f %.2f facing %.0f deg: %s\n",
                        "spawn", carInfo, x, y, deg, pNew ? "ok" : "refused");
                if (pNew && pNew->mCarSprite)
                {
                    LogLine("[newcar] it sits at %.2f %.2f z %.2f\n", ToF(pNew->mCarSprite->mXy.x),
                            ToF(pNew->mCarSprite->mXy.y), ToF(pNew->mCarSprite->mZpos));
                }
                // Ask the player's own enter-car objective to board it (the same objective the Enter key sets in
                // Player::HandleControls), so the state machine walks him in and drives it.
                if (pNew && pPed)
                {
                    pPed->SetObjective2(objectives_enum::no_obj_0);
                    pPed->SetObjective(objectives_enum::enter_car_as_driver_35);
                    pPed->SetTargetObjectiveCar(pNew);
                    pPed->set_enter_car_as_passenger(0);
                    pPed->set_target_car_door(0);
                    LogLine("[newcar] player told to board as driver\n");
            }
        }
    }
    // REG2_3D_VIEWDBG=1: every 240 frames the game's view box (widened by ViewBoundsExtra in the 3D view), and how
    // many model instances the frame drew.
    if (getenv("REG2_3D_VIEWDBG"))
    {
        static int sViewDbgFrames;
        if ((sViewDbgFrames++ % 240) == 0 && gViewCamera)
        {
            LogLine("[viewbox] extra %.1f box %.1f..%.1f %.1f..%.1f models %d\n", ViewBoundsExtra(),
                    gViewCamera->mViewBounds.mLeft.ToFloat(), gViewCamera->mViewBounds.mRight.ToFloat(),
                    gViewCamera->mViewBounds.mTop.ToFloat(), gViewCamera->mViewBounds.mBottom.ToFloat(),
                    PortModels3DDraw::Count());
        }
    }
    if (getenv("REG2_3D_TESTFX"))
    {
        // Six sample effect quads in front of the camera: smoke, fire, spark, water, flash, spent casing.
        static const float kFxColours[6][4] = {{0.55f, 0.55f, 0.55f, 0.70f},
                                               {1.00f, 0.90f, 0.70f, 1.00f},
                                               {1.00f, 0.80f, 0.40f, 1.00f},
                                               {0.72f, 0.88f, 1.00f, 0.80f},
                                               {1.00f, 0.92f, 0.70f, 0.90f},
                                               {0.86f, 0.70f, 0.36f, 1.00f}};
        for (int i = 0; i < 6; i++)
        {
            const float off = (static_cast<float>(i) - 2.5f) * 0.45f;
            PortModels3DDraw::AddEffect(i, focus.mX + camera.mFwd.mX * 1.6f + camera.mRight.mX * off,
                                        focus.mY + camera.mFwd.mY * 1.6f + camera.mRight.mY * off, focus.mZ + 0.15f,
                                        i == 5 ? 0.36f : 0.42f, i == 5 ? 0.12f : 0.42f, 0.0f, kFxColours[i], i != 0);
        }
    }
    if (const char* pTest = getenv("REG2_3D_TESTMODEL"))
    {
        // A single model held in front of the camera, for checking one file's geometry and colours.
        // REG2_3D_TESTCAR=<car model> picks the car by its number in the game's table instead of by the addons index:
        // the index is the directory order on disk, which says nothing about which car it is.
        const int test = getenv("REG2_3D_TESTPEDMODEL") ? PortModels3D::FindPed(atoi(getenv("REG2_3D_TESTPEDMODEL")))
                         : getenv("REG2_3D_TESTCAR") ? PortModels3D::FindCar(atoi(getenv("REG2_3D_TESTCAR")))
                                                     : atoi(pTest);
        // REG2_3D_TESTDIST: how far ahead of the camera the test model stands (1.6 cells by default); a wide car is
        // judged better from a few cells back, where the camera's own FOV does not bend it.
        static const float sTestDist = getenv("REG2_3D_TESTDIST") ? static_cast<float>(atof(getenv("REG2_3D_TESTDIST")))
                                                                   : 1.6f;
        const float testX = focus.mX + camera.mFwd.mX * sTestDist;
        const float testY = focus.mY + camera.mFwd.mY * sTestDist;
        const PortModels3D::Model* pTestModel = PortModels3D::Get(test);
        if (pTestModel && (pTestModel->mKind == 4 || pTestModel->mKind == 5))
        {
            // A tree or a shrub: static, so scale and facing are the whole pose.
            const char* pVegAngle = getenv("REG2_3D_TESTANGLE");
            PortModels3DDraw::Add(test, testX, testY, focus.mZ - 0.45f, 1.0f,
                                  pVegAngle ? static_cast<float>(atof(pVegAngle)) : 0.6f);
        }
        else if (pTestModel && pTestModel->mKind == 0)
        {
            static const float kTestCar[9][3] = {{0.62f, 0.13f, 0.12f}, {0.09f, 0.09f, 0.10f}, {0.82f, 0.83f, 0.86f},
                                                 {0.72f, 0.10f, 0.08f}, {0.18f, 0.17f, 0.18f}, {0.70f, 0.72f, 0.76f},
                                                 {0.82f, 0.80f, 0.72f}, {0.30f, 0.30f, 0.32f}, {0.10f, 0.11f, 0.13f}};
            const char* pAngle = getenv("REG2_3D_TESTANGLE");
            // The sprite the test car stands in for, so a model can be judged with its own art on its own roof:
            // REG2_3D_TESTSKIN=<car body sprite index>, palette and remap 0 as the atlas dump uses;
            // REG2_3D_TESTSKINREMAP=<remap variant> picks one of the car's remaps (the paint the game hands a live car
            // of that type — a strongly recoloured art the analyser has to read too).
            const STexture* pSkin = nullptr;
            if (const char* pSkinIdx = getenv("REG2_3D_TESTSKIN"))
            {
                if (gTextureCache_15D8)
                {
                    const int skinIdx = atoi(pSkinIdx);
                    const int skinRemap = getenv("REG2_3D_TESTSKINREMAP") ? atoi(getenv("REG2_3D_TESTSKINREMAP")) : 0;
                    if (skinRemap > 0 && gTextureCache_15D8->mCarRemapTextures.mpTextures &&
                        skinRemap < gTextureCache_15D8->mCarRemapTextures.mRemapsPerSprite)
                    {
                        pSkin = gTextureCache_15D8->mCarRemapTextures.GetRemappedTexture(static_cast<s16>(skinIdx),
                                                                                         static_cast<s16>(skinRemap));
                    }
                    else
                    {
                        pSkin = gTextureCache_15D8->GetSpriteTexture(sprite_types_enum::car_2, skinIdx,
                                                                     palette_types_enum::sprites_2, 0);
                    }
                }
            }
            // With a skin the colours come from that sprite the way a live car's do (ReadCarLook: every part's colour
            // sampled per material class), so the test model's lacquer matches the art it wears instead of the fixed
            // red of kTestCar; without a skin the fixed colours stand.
            float testColours[9][3];
            memcpy(testColours, kTestCar, sizeof(testColours));
            if (pSkin)
            {
                ReadCarLook(pSkin, testColours);
            }
            // REG2_3D_TESTDAMAGE=0..1 shows the damage shading on the test car without having to crash one first.
            const char* pDamage = getenv("REG2_3D_TESTDAMAGE");
            const char* pLamps = getenv("REG2_3D_TESTLAMPS");
            float planWidth = 0.0f, planLength = 0.0f;
            if (gGtx_0x106C)
            {
                if (const car_info* pCarInfo = gGtx_0x106C->get_car_info_4BF1F0(static_cast<u8>(pTestModel->mNumber)))
                {
                    planWidth = static_cast<float>(pCarInfo->w) / 64.0f;
                    planLength = static_cast<float>(pCarInfo->h) / 64.0f;
                }
            }
            // REG2_3D_TESTDOORS=<0..1> swings the test car's doors open, so a door panel can be judged without
            // having to get a pedestrian into a car first.
            float testDoors[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            if (const char* pDoors = getenv("REG2_3D_TESTDOORS"))
            {
                const float open = static_cast<float>(atof(pDoors));
                const int only = getenv("REG2_3D_TESTDOORIDX") ? atoi(getenv("REG2_3D_TESTDOORIDX")) : -1;
                for (int d = 0; d < 4; d++)
                {
                    testDoors[d] = (only < 0 || only == d) ? open : 0.0f;
                }
            }
            // REG2_3D_TESTTURRET=<radians>: turns the test car's roof turret, so the tank's cannon / fire truck's
            // water cannon can be judged turned without driving one in game.
            const char* pTurret = getenv("REG2_3D_TESTTURRET");
            // REG2_3D_TESTWRECK=1: the test car shown as a wreck (the burnt-out body dropped on its springs), without
            // having to burn one in game.
            const float testWreck = getenv("REG2_3D_TESTWRECK") ? 1.0f : 0.0f;
            PortModels3DDraw::AddCar(test, testX, testY, focus.mZ - 0.45f, 1.0f,
                                     pAngle ? static_cast<float>(atof(pAngle)) : 1.2f, testColours, pSkin,
                                     pDamage ? static_cast<float>(atof(pDamage)) : 0.0f,
                                     pLamps ? static_cast<unsigned int>(strtoul(pLamps, nullptr, 0)) : 0u, planWidth,
                                     planLength, testDoors, false,
                                     pTurret ? static_cast<float>(atof(pTurret)) : 0.0f, 0.0f, 0.0f, testWreck);
        }
        else if (pTestModel && pTestModel->mKind == 2)
        {
            // An authored street object (the phone booth): held in front of the camera with a phone's own colours,
            // so the booth's palette and its procedural grime can be judged without finding one on the map.
            static const float kTestObject[4][3] = {{0.28f, 0.42f, 0.51f}, {0.09f, 0.09f, 0.10f},
                                                    {0.62f, 0.64f, 0.66f}, {0.86f, 0.24f, 0.08f}};
            const char* pObjectAngle = getenv("REG2_3D_TESTANGLE");
            PortModels3DDraw::AddObject(test, testX, testY, focus.mZ - 0.45f, 1.0f,
                                        pObjectAngle ? static_cast<float>(atof(pObjectAngle)) : 1.2f, kTestObject,
                                        0.0f);
        }
        else
        {
            static const float kTestPed[8][3] = {{0.15f, 0.25f, 0.60f}, {0.20f, 0.20f, 0.24f}, {0.66f, 0.46f, 0.34f},
                                                 {0.16f, 0.10f, 0.06f}, {0.10f, 0.10f, 0.10f}, {0.15f, 0.25f, 0.60f},
                                                 {0.10f, 0.11f, 0.12f}, {0.09f, 0.09f, 0.10f}};
            float pedColours[8][3];
            memcpy(pedColours, kTestPed, sizeof(pedColours));
            unsigned int testOutfit = 0u;
            // REG2_3D_TESTPED=<remap>: the body wears the colours and the garments of that pedestrian look on the
            // character body (the model's own block), sampled from its sprite the way the game's peds are — so a
            // look can be judged with a real palette and outfit on it. The player's look (25) takes the render's own
            // palette instead.
            if (const char* pRemap = getenv("REG2_3D_TESTPED"))
            {
                const int remap = atoi(pRemap);
                // The model's own body block: ped_000 is the civilian block (0), ped_158 the character (158) and
                // ped_316 the cop (316) — the look is painted for one of them.
                const int pedBlock = pTestModel && pTestModel->mNumber == 316 ? 316
                                     : (pTestModel && pTestModel->mNumber == 158 ? 158 : 0);
                const PortPedLooks::Look lk = PortPedLooks::Of(pedBlock, remap);
                testOutfit = lk.mOutfit;
                if (lk.mOwnColours)
                {
                    memcpy(pedColours, PortPedLooks::kPlayerColours, sizeof(pedColours));
                }
                else if (gTextureCache_15D8)
                {
                    const STexture* pPedSprite = gTextureCache_15D8->GetSpriteTexture(
                        sprite_types_enum::ped_3, static_cast<u16>(pedBlock), palette_types_enum::ped_remaps_4,
                        remap);
                    if (pPedSprite)
                    {
                        bool bareArms = false;
                        SamplePedColours(pPedSprite, pedColours, &bareArms);
                        if (bareArms)
                        {
                            testOutfit |= PortModels3DDraw::kPedBareArms;
                        }
                    }
                }
                LogLine("[testped] remap %d %s: outfit 0x%x shirt %.2f %.2f %.2f pants %.2f %.2f %.2f skin %.2f %.2f "
                        "%.2f sleeve %.2f %.2f %.2f\n",
                        remap, lk.mName[0] ? lk.mName : "-", testOutfit, pedColours[0][0], pedColours[0][1],
                        pedColours[0][2], pedColours[1][0], pedColours[1][1], pedColours[1][2], pedColours[2][0],
                        pedColours[2][1], pedColours[2][2], pedColours[5][0], pedColours[5][1], pedColours[5][2]);
            }
            const char* pPedAngle = getenv("REG2_3D_TESTANGLE");
            const float testAngle = pPedAngle ? static_cast<float>(atof(pPedAngle)) : 1.2f;
            const char* pJump = getenv("REG2_3D_TESTJUMP");
            // REG2_3D_TESTWEAPON=<0|1|2> and REG2_3D_TESTATTACK=1: the armed walk/run pose (one hand, two hands,
            // raised to the aim) on the test body.
            const float testWeapon =
                getenv("REG2_3D_TESTWEAPON") ? static_cast<float>(atof(getenv("REG2_3D_TESTWEAPON"))) : 0.0f;
            const float testAttack = getenv("REG2_3D_TESTATTACK") ? 1.0f : 0.0f;
            // REG2_3D_TESTHAIR=<0..8>: which of the ped model's hair styles the test body wears.
            const int testHair = getenv("REG2_3D_TESTHAIR") ? atoi(getenv("REG2_3D_TESTHAIR")) : 0;
            // REG2_3D_TESTPUNCH=<0..1>: the Punching_4 frame progress; REG2_3D_TESTRECOIL=<0..1>: the shot's kick.
            const float testPunch = getenv("REG2_3D_TESTPUNCH") ? static_cast<float>(atof(getenv("REG2_3D_TESTPUNCH")))
                                                                 : -1.0f;
            const float testRecoil =
                getenv("REG2_3D_TESTRECOIL") ? static_cast<float>(atof(getenv("REG2_3D_TESTRECOIL"))) : 0.0f;
            // REG2_3D_TESTWEAPONMODEL=<0..10>: the shape in the test body's hand (weapons/wpn_<type>.glb, one per
            // weapon_type in Source/enums.hpp: a pistol, a machine pistol, a launcher, a shocker, a bottle, a
            // grenade, a shotgun, a baton, a flamethrower, a silenced smg, the paired pistols), so the armed pose
            // and the gun itself can be judged together.
            const int testWeaponModel =
                getenv("REG2_3D_TESTWEAPONMODEL") ? atoi(getenv("REG2_3D_TESTWEAPONMODEL")) : -1;
            // The test body's own pose never eases: the pose switches above are the pose, punch included.
            const float testGuard = testPunch >= 0.0f ? 1.0f : 0.0f;
            // REG2_3D_TESTSMOKE=<0..1>: the posed test body as a smoker, the hand (and the cigarette in it) at the
            // lips at 1 — the same pose the game's Smoking_35 frames drive in the street.
            const float testSmoke =
                getenv("REG2_3D_TESTSMOKE") ? static_cast<float>(atof(getenv("REG2_3D_TESTSMOKE"))) : 0.0f;
            // The source key the test body stands for, so REG2_3D_TESTMUZZLE can ask the renderer where the gun in
            // its hand ends (the same PedMuzzle a real shot's flash is placed with).
            static const int kTestPedSource = 0;
            const void* pTestSource = getenv("REG2_3D_TESTMUZZLE") ? static_cast<const void*>(&kTestPedSource)
                                                                   : nullptr;
            if (const char* pProne = getenv("REG2_3D_TESTPRONE"))
            {
                // REG2_3D_TESTPRONE=<fall 0..1>[,<0|1 on his back>[,<0|1 twisted pose>]]: a posed lying body, the same
                // way TESTWALK poses a standing one.
                const float fall = atof(pProne);
                const char* pComma = strchr(pProne, ',');
                const int lieDir = pComma ? atoi(pComma + 1) : 0;
                const char* pComma2 = pComma ? strchr(pComma + 1, ',') : nullptr;
                const int liePose = pComma2 ? atoi(pComma2 + 1) : 0;
                PortModels3DDraw::AddPedLying(test, testX, testY, focus.mZ - 0.45f, 1.0f, testAngle, pedColours,
                                              fall > 0.0f ? fall : 1.0f, testOutfit, lieDir, liePose);
            }
            else if (const char* pWalk = getenv("REG2_3D_TESTWALK"))
            {
                // A posed body in front of the camera: phase from the switch, full swing. The walk cycle can only be
                // judged by looking at a pose, and a headless run never has a pedestrian close enough for that.
                // REG2_3D_TESTWALK=<phase>[,<run>]: the run blend as well, so a running pose can be posed beside a
                // walking one.
                float testRun = 0.0f;
                sscanf(pWalk, "%*[^,],%f", &testRun);
                PortModels3DDraw::AddPed(test, testX, testY, focus.mZ - 0.45f, 1.0f, testAngle, pedColours,
                                         static_cast<float>(atof(pWalk)), 1.0f, 0.0f, false, testWeapon,
                                         testAttack, testHair, 0, 0, testPunch, testRecoil, testOutfit, testSmoke,
                                         testRun, testWeaponModel, 0, 0.0f, 0.0f, 0.0f, testGuard, pTestSource);
            }
            else if (const char* pPose = getenv("REG2_3D_TESTPOSE"))
            {
                // REG2_3D_TESTPOSE=<1..3>[,<t>]: the car poses (1 getting in, 2 getting out, 3 pulled out) at frame
                // progress t; REG2_3D_TESTPOSE=4: the electrocuted body shaking.
                const int kind = atoi(pPose);
                const char* pComma = strchr(pPose, ',');
                const float t = pComma ? static_cast<float>(atof(pComma + 1)) : 0.5f;
                const int climb = kind >= 1 && kind <= 3 ? kind : 0;
                const float shock = kind == 4 ? 1.0f : 0.0f;
                const float clock = kind == 4 ? static_cast<float>(SDL_GetTicks()) * 0.001f : 0.0f;
                PortModels3DDraw::AddPed(test, testX, testY, focus.mZ - 0.45f, 1.0f, testAngle, pedColours, clock,
                                         0.0f, 0.0f, false, testWeapon, testAttack, testHair, 0, 0, testPunch,
                                         testRecoil, testOutfit, 0.0f, 0.0f, -1, climb, t, shock);
            }
            else if (pJump)
            {
                // The pose in the air: 0..1 through the game's jump frames, and REG2_3D_TESTVAULT=1 for the jump over
                // a vehicle instead of a plain one.
                PortModels3DDraw::AddPed(test, testX, testY, focus.mZ - 0.45f, 1.0f, testAngle, pedColours, 0.0f, 0.0f,
                                         static_cast<float>(atof(pJump)), getenv("REG2_3D_TESTVAULT") != nullptr,
                                         testWeapon, testAttack, testHair, 0, 0, testPunch, testRecoil, testOutfit,
                                         0.0f, 0.0f, testWeaponModel, 0, 0.0f, 0.0f, 0.0f, testGuard, pTestSource);
            }
            else
            {
                PortModels3DDraw::AddPed(test, testX, testY, focus.mZ - 0.45f, 1.0f, testAngle, pedColours, 0.0f, 0.0f,
                                         0.0f, false, testWeapon, testAttack, testHair, 0, 0, testPunch, testRecoil,
                                         testOutfit, testSmoke, 0.0f, testWeaponModel, 0, 0.0f, 0.0f, 0.0f, testGuard,
                                         pTestSource);
            }
            if (pTestSource)
            {
                // REG2_3D_TESTMUZZLE=1: the shot flash the game spawns, drawn where the renderer says the gun in the
                // test body's hand ends — the placement a live shot takes (HideSprite's muzzle flash branch).
                // Ordered before the body so the body is drawn the frame the muzzle is asked about; the record is
                // then a frame old only by the time this is read, which PedMuzzle allows for.
                float muzzle[3];
                if (PortModels3DDraw::PedMuzzle(pTestSource, muzzle))
                {
                    const float col[4] = {1.0f, 0.94f, 0.70f, 0.9f};
                    PortModels3DDraw::AddEffect(4, muzzle[0], muzzle[1], muzzle[2], 0.22f, 0.22f, 0.0f, col, true,
                                                false, true);
                }
            }
        }
        // A ground decal held on the floor in front of the camera: the same quad a skid mark or a blood pool takes,
        // so the flat path can be looked at without having to run someone over first.
        if (getenv("REG2_3D_TESTDECAL") && gTextureCache_15D8 && pSprite)
        {
            const STexture* pDecal = gTextureCache_15D8->GetSpriteTexture(pSprite->mSpriteTypeEnum, pSprite->mTypeSpriteIdx,
                                                                         pSprite->mPaletteType, pSprite->mRemap);
            if (pDecal)
            {
                const float rightX = camera.mRight.mX, rightY = camera.mRight.mY;
                PortModels3DDraw::AddFlatSprite(pDecal, testX + rightX * 0.9f, testY + rightY * 0.9f, focus.mZ - 0.45f,
                                                1.6f, 1.6f, 0.6f);
            }
        }
    }
    // REG2_3D_GRIDDBG=1: four small flat markers one cell either side of the feet, on the floor. From straight above
    // they measure the picture's scale directly — the distance from the middle to a marker is one cell — which is
    // what the top-down audit has to match to the game's own view before the two pictures can be compared.
    if (getenv("REG2_3D_GRIDDBG") && gTextureCache_15D8 && pSprite)
    {
        const STexture* pMark = gTextureCache_15D8->GetSpriteTexture(pSprite->mSpriteTypeEnum, pSprite->mTypeSpriteIdx,
                                                                    pSprite->mPaletteType, pSprite->mRemap);
        if (pMark)
        {
            // The floor the character stands on, not the focus above the feet, so the markers carry no parallax.
            const float floorZ = focus.mZ - kFocusHeight + 0.02f;
            static const float kOffset[4][2] = {{1.0f, 0.0f}, {-1.0f, 0.0f}, {0.0f, 1.0f}, {0.0f, -1.0f}};
            for (int i = 0; i < 4; i++)
            {
                PortModels3DDraw::AddFlatSprite(pMark, focus.mX + kOffset[i][0], focus.mY + kOffset[i][1], floorZ, 0.3f,
                                                0.3f, 1.0f);
            }
        }
    }

    GatherFrameLights(focus, levelLight);
    // REG2_3D_MAPLIGHTS=1: the map's own light table, which is where the original put its street lamps — the same
    // data the game hands to gLight_1D4CC. Counts and a sample, because the table runs to thousands of entries and
    // the question is what a lamp entry looks like.
    {
        static const bool sMapLights = getenv("REG2_3D_MAPLIGHTS") != NULL;
        static int sMapLightFrame;
        if (sMapLights && gMap_0x370 && (sMapLightFrame++ % 120) == 0)
        {
            fprintf(stderr, "[maplights] %d entries\n", (int)gMap_0x370->mNumLights);
            int shown = 0;
            for (int i = 0; i < (int)gMap_0x370->mNumLights && shown < 12; i++)
            {
                const gmp_map_light& l = gMap_0x370->mpLightData[i];
                const float lx = static_cast<float>(l.mX), ly = static_cast<float>(l.mY);
                const float dx = lx - focus.mX, dy = ly - focus.mY;
                if (shown < 0)
                {
                    continue;
                }
                fprintf(stderr, "[maplights] %d: %d %d z %d radius %d argb %08x intensity %d shape %d on %d off %d\n",
                        i, (int)l.mX, (int)l.mY, (int)l.mZ, (int)l.mRadius, (unsigned)l.mArgb, (int)l.mIntensity,
                        (int)l.mShape, (int)l.mOnTime, (int)l.mOffTime);
                shown++;
            }
        }
    }

    sProfOn = getenv("REG2_3D_PROF") != nullptr;
    static bool sProfLogInit;
    if (!sProfLogInit)
    {
        sProfLogInit = true;
        const char* pProfLog = getenv("REG2_3D_FRAMELOG");
        sProfLog = pProfLog && *pProfLog ? fopen(pProfLog, "w") : nullptr;
    }
    sProfTiming = sProfOn || sProfLog;
    const Uint64 profEntry = SDL_GetTicksNS();
    if (sProfTiming && sProfLastEntry)
    {
        sProfFramePeriodMs = static_cast<double>(profEntry - sProfLastEntry) * 1e-6;
        sProfPeriodMs += sProfFramePeriodMs;
    }
    sProfLastEntry = profEntry;
    AddMapTreeModels();
    AddCraneArt();
    AddStaticObjectModels();
    // Turn 556: cars and bodies dissolve in when the game hands them in and a fading ghost carries on for a moment
    // when it drops them, instead of popping. Only the 3D view's own models take part: the top-down 3D view draws the
    // sprites with shadow-only models, and during the view switch the swoop gates the models itself.
    if (!sTopDown3D && ViewTransitionModelBlend() >= 0.999f)
    {
        PortModels3DDraw::UpdateModelFades(sWalkDt);
    }
    else
    {
        PortModels3DDraw::ResetModelFades();
    }
    // The model/sprite shot capture for the Vulkan migration's V2 check (vkmodels, glmodels): armed here so it sees
    // this frame's shadow depth passes (the casters) and then its colour pass.
    PortPass3D::BeginModelCapture();
    // Turn 306: in Vulkan-only mode (the default since turn 341, REG2_3D_VULKANFRAME=0 turns it off) the GL 3D
    // passes only feed the capture — the world, the model and sprite cards, the sky and the GL post pass are not
    // rasterised, and the Vulkan picture is the 3D frame. Sampled once, so every pass of this frame agrees.
    const bool vkOnly = PortPass3D::VulkanOnly();
    // REG2_3D_NOMODELSHADOW=1: comparison switch for the Vulkan V3 world-only shadow passes — the depth maps hold the
    // world alone (models and sprite cards are skipped as casters), the same content the Vulkan world pass renders.
    static const bool sNoModelShadow = getenv("REG2_3D_NOMODELSHADOW") != nullptr;
    // The sun's pass first: the same blocks and bodies seen from the sun, into a depth map the lighting samples. It
    // moves with the clock, so a low sun lays long shadows across the street and noon keeps them under the cars.
    PortPass3D::SetShadowExtent(0.0f);
    // The far cascade covers 560 cells a side at 8192 texels: it is redrawn only when the box steps on to its next
    // four-cell position, when the sun has moved, or when the box's extent changes (the top-down view keeps its own
    // small box and its own cache the same way). Nothing that moves is left out by that: a model or a sprite never
    // reaches past the game's own ten-cell drawing range, so everything the far map holds beyond the map itself is
    // static, and the near cascade — seven times smaller, redrawn every frame — covers the bodies. The snapped
    // centre is the one both cascades sample with (uLightCentre is shared), so the map stays aligned with the shader.
    static PortPass3D::Vec3 sFarBox = {0.0f, 0.0f, 0.0f};
    static PortPass3D::Vec3 sFarSun = {0.0f, 0.0f, 0.0f};
    static float sFarExtent;
    static unsigned int sFarWorld;
    static bool sFarValid;
    // The snap step is the desktop's 4 cells, a phone's 8 (PortPass3D::ShadowSnap): the box is redrawn only when the
    // character crosses a cell of this grid, and a phone pays for that redraw with a slower map.
    const float snap = static_cast<float>(PortPass3D::ShadowSnap());
    const PortPass3D::Vec3 farBox = {floorf(focus.mX / snap) * snap + snap * 0.5f,
                                     floorf(focus.mY / snap) * snap + snap * 0.5f,
                                     floorf(focus.mZ / snap) * snap + snap * 0.5f};
    const PortPass3D::Sun farSun = PortPass3D::EffectiveSun();
    const bool farSunMoved = fabsf(farSun.mToSun.mX - sFarSun.mX) + fabsf(farSun.mToSun.mY - sFarSun.mY) +
                                 fabsf(farSun.mToSun.mZ - sFarSun.mZ) >
                             0.002f;
    const bool shadowsOn = !getenv("REG2_3D_NOSHADOWS") && PortPass3D::SunShadowsEnabled();
    const float farExtent = PortPass3D::ShadowExtent();
    const unsigned int farWorld = PortWorld3D::VulkanGeneration();
    if (!shadowsOn)
    {
        sFarValid = false;
    }
    // Turn 457: in the Vulkan frame path the backend keeps its own far shadow map across frames, keyed by the same
    // box, sun and extent this cache uses (vk3d.cpp), so the far pass's capture walk only runs when the box steps —
    // as the GL far map's own redraw. The capture is still forced when the backend's shadow cache is switched off
    // for an A/B (REG2_3D_VKSHADOWEACH / REG2_3D_VKSHADOWNOCACHE) and on a frame the GL path itself draws.
    static const bool sVkShadowCache = getenv("REG2_3D_VKSHADOWEACH") == nullptr && getenv("REG2_3D_VKSHADOWNOCACHE") == nullptr;
    const bool farCachedInVulkan = vkOnly && sVkShadowCache;
    // A vkmodels capture frame redraws the far map even when its cache would skip it: the capture needs this frame's
    // caster draws (PortPass3D::ModelCaptureArmed).
    if (shadowsOn &&
        (!sFarValid || farBox.mX != sFarBox.mX || farBox.mY != sFarBox.mY || farBox.mZ != sFarBox.mZ ||
         farSunMoved || farExtent != sFarExtent || farWorld != sFarWorld ||
         (PortPass3D::ModelCaptureArmed() && !farCachedInVulkan)) &&
        PortPass3D::BeginShadow(farBox))
    {
        const ProfScope prof(sProfTiming ? kProfFarShadow : -1);
        if (!vkOnly)
        {
            PortWorld3D::Draw(gl);
        }
        // The depth map keeps the side of every model that faces the sun: that is the silhouette the sun sees, so
        // a car's shadow is its whole body and a glass canopy (the bubble, the teardrop) is in the map too. The
        // far side only — what the front-face culling left there — stored a depth a car's height below the roof
        // and shortened every vehicle shadow to a stub. Self-shadowing is what the lookup's bias is for.
        if (!sNoModelShadow)
        {
            PortModels3DDraw::Draw(gl);
        }
        PortPass3D::EndShadow();
        sFarBox = farBox;
        sFarSun = farSun.mToSun;
        sFarExtent = farExtent;
        sFarWorld = farWorld;
        sFarValid = true;
    }
    // The near cascade: the same sun into a 32-cell box around the character, on a map of its own — the far box
    // leaves each shadow texel 6.8 cm wide, which is why 3D shadows read soft next to the top-down view's 1 cm.
    // REG2_3D_NONEARSHADOW=1 skips it (comparison / measurement).
    // Turn 382: the near map is the static world plus the frame's instances, so a frame where the box, the sun and
    // the casters are the ones the map already holds needs no redraw at all — standing still, the pause menu, a quiet
    // street. The caster hash is the one the lamp tiles cache by (PortModels3DDraw::ShadowCasterHash: position, pose,
    // gait, doors, sprite cards), taken over the reach the models pass culls its casters with. The map then holds
    // exactly what a redraw would have written.
    static PortPass3D::Vec3 sNearBox = {0.0f, 0.0f, 0.0f};
    static PortPass3D::Vec3 sNearSun = {0.0f, 0.0f, 0.0001f};
    static unsigned int sNearCasters;
    // A re-baked world (a level change) invalidates the near map even at the same box and sun: its blocks are new.
    static unsigned int sNearWorld;
    static bool sNearValid;
    const bool nearOn = shadowsOn && !getenv("REG2_3D_NONEARSHADOW");
    if (!nearOn)
    {
        sNearValid = false;
    }
    unsigned int nearCasters = 0;
    if (nearOn && !sNoModelShadow)
    {
        nearCasters = PortModels3DDraw::ShadowCasterHash(farBox.mX, farBox.mY, farBox.mZ,
                                                         PortPass3D::NearShadowExtent() * 1.42f + 8.0f);
    }
    static const bool sNoNearCache = getenv("REG2_3D_NONEARCACHE") != nullptr;
    const bool nearStale = sNoNearCache || !sNearValid || farBox.mX != sNearBox.mX || farBox.mY != sNearBox.mY ||
                           farBox.mZ != sNearBox.mZ ||
                           fabsf(farSun.mToSun.mX - sNearSun.mX) + fabsf(farSun.mToSun.mY - sNearSun.mY) +
                                   fabsf(farSun.mToSun.mZ - sNearSun.mZ) >
                               0.002f ||
                           nearCasters != sNearCasters || farWorld != sNearWorld ||
                           PortPass3D::ModelCaptureArmed();
    if (nearOn && nearStale && PortPass3D::BeginShadowNear(farBox))
    {
        const ProfScope prof(sProfTiming ? kProfNearShadow : -1);
        if (!vkOnly)
        {
            PortWorld3D::Draw(gl);
        }
        if (!sNoModelShadow)
        {
            PortModels3DDraw::Draw(gl);
        }
        PortPass3D::EndShadowNear();
        sNearBox = farBox;
        sNearSun = farSun.mToSun;
        sNearCasters = nearCasters;
        sNearWorld = farWorld;
        sNearValid = true;
    }
    // The frame's nearby lamps (street lamps at night, car headlights) each get a perspective depth tile, drawn from
    // the same blocks and bodies: up to kLampShadowSlots lights, so a lamp's pool keeps its shadows before the lamp
    // becomes the nearest one. Without a light near the view this does nothing, so a daylight street pays nothing.
    if (!getenv("REG2_3D_NOSHADOWS") && !getenv("REG2_3D_NOLAMPSHADOW") && PortPass3D::BeginLampShadows(focus) > 0)
    {
        const ProfScope prof(sProfTiming ? kProfLampShadow : -1);
        const PortPass3D::Camera& lampShadowCam = PortPass3D::GetCamera();
        static const bool sNoLampViewCull = getenv("REG2_3D_NOLAMPVIEWCULL") != NULL;
        int lampsDrawn = 0;
        int lampsSkipped = 0;
        for (int slot = 0; slot < PortPass3D::kLampShadowSlots; slot++)
        {
            if (!PortPass3D::LampShadowSlotActive(slot))
            {
                continue;
            }
            PortPass3D::Vec3 lampCentre;
            float lampReach = 0.0f;
            PortPass3D::LampShadowSlotSphere(slot, &lampCentre, &lampReach);
            // A lamp whose pool cannot touch the view (behind the camera, off to the side) is not drawn this frame:
            // the tile is sampled only by pixels inside the pool, so a stale tile there shows nothing. Every slot
            // is drawn again in the frame its light comes on screen.
            if (!sNoLampViewCull && lampShadowCam.mValid &&
                !SphereInCameraView(lampShadowCam, lampCentre, lampReach + 2.0f))
            {
                lampsSkipped++;
                continue;
            }
            // Same light at the same spot with the same casters around it: the tile still holds this frame's
            // shadows and the pass (world + every model, one per slot) can be skipped.
            static const bool sNoLampTileCache = getenv("REG2_3D_NOLAMPSHADOWCACHE") != NULL;
            unsigned int casterHash = 0;
            if (!sNoLampTileCache && !PortPass3D::ModelCaptureArmed())
            {
                casterHash = PortModels3DDraw::ShadowCasterHash(lampCentre.mX, lampCentre.mY, lampCentre.mZ,
                                                                lampReach + 2.0f);
                const LampShadowTileCache& tile = sLampTileCache[slot];
                if (tile.mValid && tile.mHash == casterHash && fabsf(tile.mX - lampCentre.mX) < 0.01f &&
                    fabsf(tile.mY - lampCentre.mY) < 0.01f && fabsf(tile.mZ - lampCentre.mZ) < 0.01f)
                {
                    lampsSkipped++;
                    continue;
                }
            }
            if (!PortPass3D::BeginLampShadowPass(slot))
            {
                continue;
            }
            if (!vkOnly)
            {
                PortWorld3D::Draw(gl);
            }
            // Same as the sun's passes: no culling, so the map keeps the surface facing the lamp (the top of a
            // roof, the shoulder of a body) and the shadow a car or a body throws under a street lamp is its whole
            // silhouette.
            if (!sNoModelShadow)
            {
                PortModels3DDraw::Draw(gl);
            }
            PortPass3D::EndLampShadowPass();
            lampsDrawn++;
            if (!sNoLampTileCache)
            {
                LampShadowTileCache& tile = sLampTileCache[slot];
                tile.mX = lampCentre.mX;
                tile.mY = lampCentre.mY;
                tile.mZ = lampCentre.mZ;
                tile.mHash = casterHash;
                tile.mValid = true;
            }
        }
        if (getenv("REG2_3D_LAMPVIEWDBG") && (sFrameCounter % 60) == 0)
        {
            LogLine("[lampview] slots drawn %d skipped %d\n", lampsDrawn, lampsSkipped);
        }
    }

    // The water's planar reflection: the same world, models and sprites seen from the camera mirrored across the
    // water plane, into a target the water shader samples with its wave normal bending the lookup. Rendered after
    // the shadow maps (the reflection is lit and shadowed like the rest) and before the sky composited target;
    // classic lighting has no water shader, so it skips the extra pass entirely.
    {
        const ProfScope prof(sProfTiming ? kProfReflection : -1);
        bool reflected = false;
        const float waterZ = PortWorld3D::WaterSurfaceZ();
        // The mirror is a whole second scene — measured at a third of the frame — and the water shader only samples
        // it where water is drawn, so it is rendered only while there is water in the view
        // (REG2_3D_WATERREFLECT=1 forces it, for a comparison).
        const bool waterSeen = PortWorld3D::WaterInView() || getenv("REG2_3D_WATERREFLECT") != nullptr;
        // Turn 597: a wet street's puddles reflect the city too (world_frag_main.glsl), so the mirror also has to be
        // rendered when the weather has left standing water on the street — a wet frame with no water on screen
        // used to skip the second scene and the puddles kept only the analytic sky. REG2_3D_PUDDLEREFLECT=0/1 turns
        // the puddle case off/on for an A/B.
        bool puddleSeen = PortPass3D::WeatherWet() > 0.04f;
        if (const char* pPuddle = getenv("REG2_3D_PUDDLEREFLECT"))
        {
            puddleSeen = atoi(pPuddle) != 0;
        }
        const bool mirrorSeen = waterSeen || puddleSeen;
        // The plane of the mirror: the water surface while water is actually on screen (the water shader samples the
        // mirror across that plane). A wet street with no water showing is mirrored across the street plane instead
        // — in a level whose streets sit a level above the canals a mirror taken across the water shows the street
        // its own underside, not the city above it. The street's plane is the ground under the camera's focus,
        // rounded to the level's plane (levels are drawn on z = level + 1).
        const bool waterShowing = waterSeen && PortWorld3D::WaterVisible();
        float mirrorZ = waterZ;
        if (!waterShowing && puddleSeen)
        {
            const float streetZ = floorf(LampGroundZ(focus.mX, focus.mY) + 0.5f);
            if (streetZ > 0.5f && streetZ < 100.0f)
            {
                mirrorZ = streetZ;
            }
        }
        // The mirror is a whole second scene. A phone skips it unless REG2_3D_WATERREFLECT asks for it (turn 277);
        // REG2_3D_NOWATERREFLECT turns it off anywhere; the water then falls back to its analytic sky reflection.
        static const bool sReflectAllowed = [] {
            if (getenv("REG2_3D_NOWATERREFLECT"))
            {
                return false;
            }
            if (getenv("REG2_3D_WATERREFLECT"))
            {
                return true;
            }
#if defined(__ANDROID__)
            return false;
#else
            return true;
#endif
        }();
        if (getenv("REG2_3D_WATERDBG") && (sFrameCounter % 60) == 0)
        {
            fprintf(stderr, "[waterdbg] frame %d water in view %d showing %d puddles %d mirror z %.2f\n",
                    sFrameCounter, waterSeen ? 1 : 0, waterShowing ? 1 : 0, puddleSeen ? 1 : 0, mirrorZ);
        }
        if (sReflectAllowed && PortLighting::Modern() && waterZ > -100.0f && mirrorSeen)
        {
            const PortPass3D::Camera mainCam = PortPass3D::GetCamera();
            const float eyeAbove = mainCam.mEye.mZ - mirrorZ;
            if (eyeAbove > 0.05f)
            {
                PortPass3D::Camera mirror = mainCam;
                mirror.mEye.mZ = mirrorZ - eyeAbove;
                mirror.mFwd.mZ = -mainCam.mFwd.mZ;
                mirror.mUp.mZ = -mainCam.mUp.mZ;
                mirror.mRight.mZ = -mainCam.mRight.mZ;
                PortPass3D::SetCamera(mirror);
                PortPass3D::SetReflectionClip(true, mirrorZ + 0.02f);
                PortPass3D::SetMirrorZ(mirrorZ);
                // The reflection pass's frame values (mirrored camera + clip), captured for the Vulkan reflection
                // shot (vkreflect) while a model capture is armed.
                PortPass3D::CaptureReflectionFrame();
                if (PortPass3D::BeginReflection())
                {
                    if (!vkOnly)
                    {
                        PortWorld3D::Draw(gl);
                    }
                    PortModels3DDraw::Draw(gl);
                    PortPass3D::EndReflection();
                    reflected = true;
                }
                PortPass3D::SetReflectionClip(false, 0.0f);
                PortPass3D::SetCamera(mainCam);
            }
        }
        if (!reflected)
        {
            PortPass3D::SetReflectionAvailable(false);
            PortPass3D::SetMirrorZ(-1000.0f);
        }
    }

    // Compose flushes the game's queued triangles into the frame first, then the 3D pass replaces the picture there,
    // and the HUD the game draws next lands on top of it.
    PortPass3D::Begin();
    // REG2_3D_PIXELDBG=u,v: the colour of one pixel after each stage. "The wall is missing" is a claim about a pass,
    // and this says which pass left the sky there: the sky itself, the world, or nothing at all.
    static int sProbeFrames = 0;
    const auto pixelProbe = [&](const char* pStage) {
        const char* pPixelDbg = getenv("REG2_3D_PIXELDBG");
        if (!pPixelDbg)
        {
            return;
        }
        static const int sProbeFrame = getenv("REG2_3D_PICK_FRAME") ? atoi(getenv("REG2_3D_PICK_FRAME")) : 38;
        if (sProbeFrames != sProbeFrame)
        {
            return;
        }
        float pu = 0.5f, pv = 0.5f;
        if (sscanf(pPixelDbg, "%f,%f", &pu, &pv) < 2 || !pRenderer)
        {
            return;
        }
        GLint viewport[4] = {0, 0, 1, 1};
        gl.glGetIntegerv(GL_VIEWPORT, viewport);
        const int w = static_cast<int>(viewport[2]);
        const int h = static_cast<int>(viewport[3]);
        unsigned char rgba[4] = {0, 0, 0, 0};
        gl.glReadPixels(static_cast<int>(pu * static_cast<float>(w)), static_cast<int>((1.0f - pv) * static_cast<float>(h)), 1, 1,
                        GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        float depth = -1.0f;
        gl.glReadPixels(static_cast<int>(pu * static_cast<float>(w)),
                        static_cast<int>((1.0f - pv) * static_cast<float>(h)), 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT,
                        &depth);
        LogLine("[pixeldbg] %s at %.3f,%.3f on %dx%d: %d %d %d %d depth %.6f\n", pStage, pu, pv, w, h, rgba[0],
                rgba[1], rgba[2], rgba[3], depth);
    };
    pixelProbe("sky");
    {
        const ProfScope prof(sProfTiming ? kProfWorld : -1);
        if (!vkOnly)
        {
            PortWorld3D::Draw(gl);
        }
    }
    // The world-only shots of the Vulkan migration's V1 check (vkworld, glworld): answered right after the world draw,
    // before the models, the post pass and the HUD change the target.
    PortPass3D::PumpWorldShots();
    pixelProbe("world");
    // The model pass's shot for the Vulkan migration's V2 check (vkmodels, glmodels): answered right after the model
    // draw (the capture itself is armed at the top of the frame, before the shadow passes).
    if (!getenv("REG2_3D_NOMODELS"))
    {
        const ProfScope prof(sProfTiming ? kProfModels : -1);
        PortModels3DDraw::Draw(gl);
    }
    const PortPass3D::Vec3 toFocus = {focus.mX - camera.mEye.mX, focus.mY - camera.mEye.mY,
                                      focus.mZ - camera.mEye.mZ};
    const float focusDistance =
        toFocus.mX * camera.mFwd.mX + toFocus.mY * camera.mFwd.mY + toFocus.mZ * camera.mFwd.mZ;
    // The Vulkan post shot (vkpost) reads the same focus distance this frame's GL post pass gets.
    PortPass3D::SetPostFocus(focusDistance);
    {
        // Turn 479: in Vulkan-only mode the GL post/compose below do not run, so `compose` and `post` in the REG2_3D_PROF
        // line stand for the Vulkan frame render (the shots) and the composite (the upload of the picture and the
        // draw into the game's target).
        const ProfScope prof(sProfTiming && vkOnly ? kProfCompose : -1);
        PortPass3D::PumpModelShots();
    }
    pixelProbe("models");
    sProbeFrames++;
    // Turn 306: in Vulkan-only mode the GL post pass and Compose have nothing to show — the Vulkan picture below is
    // the 3D frame. A Vulkan frame that fails drops the next frame back to the GL passes (VulkanOnly), so the player
    // sees the 2D picture for that one frame and the 3D view comes back.
    if (!vkOnly)
    {
        const ProfScope prof(sProfTiming ? kProfPost : -1);
        PortPass3D::PostProcess(pRenderer, focusDistance);
    }
    else
    {
        // The post pass's one piece of per-frame state the Vulkan post also reads: the motion blur's previous camera.
        PortPass3D::AdvancePostCamera();
    }
    if (!vkOnly)
    {
        const ProfScope prof(sProfTiming ? kProfCompose : -1);
        PortPass3D::Compose(pRenderer);
    }
    // V4's per-frame composite (default since turn 341): the Vulkan picture of this frame replaces the GL 3D picture
    // in the game's target, before the game draws the HUD over it.
    {
        const ProfScope prof(sProfTiming && vkOnly ? kProfPost : -1);
        PortPass3D::CompositeVulkanFrame(pRenderer);
    }
    if (sProfTiming)
    {
        sProfFramePresentMs = static_cast<double>(SDL_GetTicksNS() - profEntry) * 1e-6;
        sProfPresentMs += sProfFramePresentMs;
    }
    ProfReport();
    // The telemetry line is written after the frame's numbers are final; the hole list once per bake.
    PortDebug3D::WriteTelemetry();
    PortDebug3D::WriteHoleCells();
    // The next frame's instances come from the next frame's sprite draws.
    PortModels3DDraw::Clear();
    AdvanceScript(true);
}

static bool sTopDownLit;
// What the top-down view's shadow map was last rendered for: the box (snapped to whole cells) and the sun's
// direction. The map is a picture of the level's static blocks, so it holds until one of those two moves.
static PortPass3D::Vec3 sTopDownShadowBox;
static PortPass3D::Vec3 sTopDownShadowSun;
static bool sTopDownShadowValid;
static unsigned int sTopDownShadowSprites;
static unsigned int sTopDownShadowCars;
static unsigned int sTopDownShadowPeds;

void TopDownLighting()
{
    // The tiles are drawn before the HUD hook PresentTpp runs in, so the sun and its shadow map have to be ready
    // by then: this is called from the game's own renderer at the start of its scene (gbh_BeginScene). Nothing of
    // the game's own projection changes — only the numbers the tile shader lights with.
    sTopDownLit = false;
    // The top-down water flag is a pointer match against the live tile textures: follow the tile table in case the
    // district's tile set was reloaded since the last frame.
    PortWorldBake::RefreshWaterTextures();
    // A reflection belongs to the 3D frame that drew it; the top-down scene never samples one.
    PortPass3D::SetReflectionAvailable(false);
    // Last frame's sprite layer is complete: it becomes the caster set of this frame's sun pass.
    const unsigned int spriteHash = PortTdSprites::Commit();
    const unsigned int carHash = PortModels3DDraw::CommitCarShadows();
    const unsigned int pedHash = PortModels3DDraw::CommitPedShadows();
    PortTdSprites::StopCapture();
    // The top-down view hears from where the game's own listener is (the character), which is what the 3D provider's
    // default placement does; once the third-person camera has moved that listener, this puts it back.
    static bool sListenerWasCamera;
    if (sTppOn)
    {
        sListenerWasCamera = true;
    }
    else if (sListenerWasCamera)
    {
        sListenerWasCamera = false;
        Miles3D_SetListenerPose(false, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f);
    }
    // reG2-3D (docs-3d/PLAN-GTA2-FRONTEND-FIX.md): the loading screen's own frames (port/src/loading.cpp) come out of
    // the frontend renderer mid-boot, before the map can be baked: no top-down lighting for them.
    if (sTppOn || sTopDown3D || !PortLighting::Modern() || !gGame_0x40 || PortLoading::Active())
    {
        // The 3D pass owns the shadow map while it is on (also the top-down 3D frame, turns 355 and 486), and in the
        // classic mode nothing lights with it.
        sTopDownShadowValid = false;
        PortModels3DDraw::ClearCarShadows();
        PortModels3DDraw::ClearPedShadows();
        return;
    }
    Player* pPlayer = gGame_0x40->mDrawPlayer;
    Ped* pPed = pPlayer ? pPlayer->GetCameraModePed() : nullptr;
    Sprite* pSprite = pPed ? pPed->GetSprite() : nullptr;
    if (!pSprite)
    {
        return;
    }
    GLRenderer* pRenderer = PortPass3D::Renderer();
    if (!pRenderer || !PortPass3D::Ensure(pRenderer))
    {
        return;
    }
    const GLFuncs& gl = PortPass3D::Funcs();
    const PortPass3D::Vec3 focus = {ToF(pSprite->mXy.x), ToF(pSprite->mXy.y), FollowedZ(pSprite) + kFocusHeight};
    // Turn 295: the eye the tile shader turns a face's normal towards is the game's own top-down camera — straight
    // above the screen's centre, mCurPos.mZ + 8 above the ground (CurrentTopDownPose). It used to be the shared
    // core's uEye, a fake camera 14 cells south and up, which turned every wall within 14 cells of the character to
    // face south: with the sun in the north (an afternoon) every wall of the 2D view came out in shade while the 3D
    // view, whose camera really is above, lit them. uEye itself stays the fake one for the water's sky reflection.
    {
        const TopDownPose pose = CurrentTopDownPose();
        const float faceX = gViewCamera ? gViewCamera->mCurPos.mX.ToFloat() : focus.mX;
        const float faceY = gViewCamera ? gViewCamera->mCurPos.mY.ToFloat() : focus.mY;
        PortPass3D::SetTopDownFaceEye(faceX, faceY, pose.mHeight);
        if (getenv("REG2_3D_CAMDBG"))
        {
            static int sFaceCount;
            if ((sFaceCount++ % 60) == 0)
            {
                fprintf(stderr, "[faceeye] %.2f %.2f %.2f (focus %.2f %.2f)\n", faceX, faceY, pose.mHeight, focus.mX,
                        focus.mY);
            }
        }
    }
    UpdateLighting(focus);
    GatherFrameLights(focus, sLevelLight);
    {
        // The eye this pass samples with (water's Fresnel, the glint's half vector): GTA2's own top-down camera —
        // south of the character, looking down the map at about 45 degrees, north up the screen.
        const float c = 0.70710678f;
        PortPass3D::Camera camera;
        camera.mEye = {focus.mX, focus.mY + 14.0f, focus.mZ + 14.0f};
        camera.mFwd = {0.0f, -c, -c};
        camera.mRight = {1.0f, 0.0f, 0.0f};
        camera.mUp = {0.0f, -c, c};
        camera.mTanHalfFov = 0.5f;
        camera.mAspect = 16.0f / 9.0f;
        camera.mValid = true;
        PortPass3D::SetCamera(camera);
    }
    BakeWorld();
    if (!PortWorld3D::HasGeometry())
    {
        return;
    }
    // The sun's depth map, from the same blocks the 3D view shadows with, plus the casters the game draws as sprites
    // (objects as upright cards, cars as their own 3D models — a car sprite is a view from above and stood up as a
    // card it threw a stacked, jagged slab). The box is kTopDownShadowExtent instead of the 3D view's 280 cells (the
    // game's own view shows about a dozen cells), and it is centred on a whole cell, so the map only has to be
    // rendered when the character steps to another cell, the sun has moved or a caster has: the blocks do not move,
    // so the picture is still exactly right while the box stays put. Measured over 240 frames: 3,6 ms a frame for
    // that pass alone, 6,7 ms the whole top-down frame against 2,4 ms in the classic mode.
    const PortPass3D::Vec3 box = {floorf(focus.mX), floorf(focus.mY), 0.0f};
    const PortPass3D::Sun sun = PortPass3D::EffectiveSun();
    const bool boxMoved = !sTopDownShadowValid || box.mX != sTopDownShadowBox.mX || box.mY != sTopDownShadowBox.mY;
    const bool sunMoved = fabsf(sun.mToSun.mX - sTopDownShadowSun.mX) + fabsf(sun.mToSun.mY - sTopDownShadowSun.mY) +
                              fabsf(sun.mToSun.mZ - sTopDownShadowSun.mZ) >
                          0.002f;
    const bool castersMoved =
        spriteHash != sTopDownShadowSprites || carHash != sTopDownShadowCars || pedHash != sTopDownShadowPeds;
    const bool sunShadowsOn = PortPass3D::SunShadowsEnabled();
    // Turn 343: the top-down view's shadow maps come from the Vulkan backend; the original GL depth passes stay in
    // the code behind REG2_3D_TDGL=1 (and on a machine without the backend).
    const bool vkShadows = PortPass3D::TopDownShadowsVulkan();
    if (!sunShadowsOn)
    {
        sTopDownShadowValid = false;
    }
    if (!getenv("REG2_3D_NOSHADOWS") && sunShadowsOn && (boxMoved || sunMoved || castersMoved))
    {
        PortPass3D::SetShadowExtent(kTopDownShadowExtent);
        if (PortPass3D::BeginShadow(box))
        {
            if (vkShadows)
            {
                // The caster draws below feed the Vulkan shot; the GL depth target is left alone.
                PortPass3D::BeginVulkanShadowCapture();
            }
            else
            {
                PortWorld3D::Draw(gl);
            }
            // The trees stand in for the foliage blocks the bake dropped from the world mesh, so the top-down sun
            // map gets them from the same tree models the 3D view draws: a park keeps the shadows of its trees.
            if (PortModels3DDraw::Ensure(gl))
            {
                AddMapTreeModels();
                PortModels3DDraw::Draw(gl);
                PortModels3DDraw::Clear();
            }
            if (!getenv("REG2_3D_TDNOSPRITES"))
            {
                // Turn 345: with the Vulkan capture armed this records the cards as quads (the GL program is not run);
                // the Vulkan shadow passes draw them with the world's depth pipeline.
                PortTdSprites::DrawShadow(gl);
            }
            if (!getenv("REG2_3D_TDNOCARMODELS"))
            {
                // The far side of the car model goes into the map: a sprite query lifted to the roof must not meet
                // the car's own near surface and shadow the sprite it belongs to.
                gl.glEnable(GL_CULL_FACE);
                gl.glCullFace(GL_FRONT);
                PortModels3DDraw::DrawCarShadows(gl);
                gl.glCullFace(GL_BACK);
                gl.glDisable(GL_CULL_FACE);
            }
            {
                // The bodies' own models: smooth gait and rotation, like the 3D view's shadows.
                gl.glEnable(GL_CULL_FACE);
                gl.glCullFace(GL_FRONT);
                PortModels3DDraw::DrawPedShadows(gl);
                gl.glCullFace(GL_BACK);
                gl.glDisable(GL_CULL_FACE);
            }
            PortPass3D::EndShadow();
            if (vkShadows)
            {
                // The sun's map only: the lamp atlas is redrawn by the block below every frame.
                PortPass3D::VulkanShadowMaps(1);
            }
            sTopDownShadowBox = box;
            sTopDownShadowSun = sun.mToSun;
            sTopDownShadowValid = true;
            sTopDownShadowSprites = spriteHash;
            sTopDownShadowCars = carHash;
            sTopDownShadowPeds = pedHash;
            // REG2_3D_TDSHADOWDBG=1: what the top-down shadow map was rendered from — the box, the sun and how many
            // of the level's batches went into it. A map rendered from nothing leaves every tile in the sun's
            // shade (the shader reads cleared depth as an occluder), which is what "no shadows in top-down" is.
            if (getenv("REG2_3D_TDSHADOWDBG"))
            {
                const PortWorld3D::Stats stats = PortWorld3D::GetStats();
                fprintf(stderr,
                        "[tdshadow] box %.0f %.0f sun %.3f %.3f %.3f shadeLo %.3f extent %.0f batches %d shadow %d/%d "
                        "sprites %d cars %d peds %d\n",
                        box.mX, box.mY, sun.mToSun.mX, sun.mToSun.mY, sun.mToSun.mZ, sun.mShadeLo,
                        PortPass3D::ShadowExtent(), stats.mBatches, stats.mShadowDrawn, stats.mShadowDropped,
                        PortTdSprites::Count(), PortModels3DDraw::CarShadowCount(), PortModels3DDraw::PedShadowCount());
            }
        }
    }
    // The nearby lamps' shadows in the top-down view: the same perspective atlas the 3D view uses, redrawn each
    // frame because a car's headlights move and the street lamps can flicker. The sun map above is cached; this
    // one is only paid for when the frame actually has a light with a pool near the character (a daylight street
    // has none, and the classic lighting mode returned long before here).
    if (!getenv("REG2_3D_NOSHADOWS") && !getenv("REG2_3D_NOLAMPSHADOW") && PortPass3D::BeginLampShadows(focus) > 0)
    {
        // This block redraws the tiles from the top-down casters (sprites, tree models), so the 3D view's per-slot
        // cache no longer describes them.
        InvalidateLampShadowTiles();
        // The tree models are the same for every slot: build the instance list once, draw it into each tile, then
        // drop it, instead of adding and clearing the same trees four times a frame.
        const bool trees = PortModels3DDraw::Ensure(gl);
        if (trees)
        {
            AddMapTreeModels();
        }
        if (vkShadows)
        {
            PortPass3D::BeginVulkanShadowCapture();
        }
        for (int slot = 0; slot < PortPass3D::kLampShadowSlots; slot++)
        {
            if (!PortPass3D::LampShadowSlotActive(slot) || !PortPass3D::BeginLampShadowPass(slot))
            {
                continue;
            }
            if (!vkShadows)
            {
                PortWorld3D::Draw(gl);
            }
            if (trees)
            {
                gl.glEnable(GL_CULL_FACE);
                gl.glCullFace(GL_FRONT);
                PortModels3DDraw::Draw(gl);
                gl.glCullFace(GL_BACK);
                gl.glDisable(GL_CULL_FACE);
            }
            if (!getenv("REG2_3D_TDNOSPRITES"))
            {
                // Turn 345: with the Vulkan capture armed this records the cards as quads (the GL program is not run);
                // the Vulkan shadow passes draw them with the world's depth pipeline.
                PortTdSprites::DrawShadow(gl);
            }
            if (!getenv("REG2_3D_TDNOCARMODELS"))
            {
                gl.glEnable(GL_CULL_FACE);
                gl.glCullFace(GL_FRONT);
                PortModels3DDraw::DrawCarShadows(gl);
                gl.glCullFace(GL_BACK);
                gl.glDisable(GL_CULL_FACE);
            }
            {
                gl.glEnable(GL_CULL_FACE);
                gl.glCullFace(GL_FRONT);
                PortModels3DDraw::DrawPedShadows(gl);
                gl.glCullFace(GL_BACK);
                gl.glDisable(GL_CULL_FACE);
            }
            PortPass3D::EndLampShadowPass();
        }
        if (trees)
        {
            PortModels3DDraw::Clear();
        }
        if (vkShadows)
        {
            PortPass3D::VulkanShadowMaps(4);
        }
    }
    // The sprite layer that follows belongs to this frame's caster set.
    PortTdSprites::BeginCapture();
    PortModels3DDraw::BeginCarShadowCapture();
    PortModels3DDraw::BeginPedShadowCapture();
    sTopDownLit = true;
}

bool TopDownLit()
{
    return sTopDownLit;
}

void ResetLevel()
{
    // A new level's map is a different set of blocks and a different style: the bake has to run again from the new
    // Level, and every GPU object built from the old one (packed VBO, tile textures, ocean) goes with it. Without
    // this BakeWorld's sWorldBaked guard skipped the bake for the whole process and the 3D view kept drawing the
    // first level's mesh, tiles and collision after a map change.
    PortWorld3D::Reset();
    sWorldBaked = false;
    sWorldFailed = false;
    InvalidateLampShadowTiles();
    sTopDownShadowValid = false;
    sPedLooks.clear();
    sDerivedSprites.clear();
    PortModels3DDraw::ResetLevel();
    ResetAimedCar();
}
} // namespace PortFrame3D
