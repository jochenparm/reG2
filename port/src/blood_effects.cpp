#include "blood_effects.hpp"
#include "Camera.hpp"
#include "Car.hpp"
#include "CarInfoTable.hpp"
#include "ObjectDefinitions.hpp"
#include "Ped.hpp"
#include "TextureCache.hpp"
#include "char.hpp"
#include "debug.hpp"
#include "enums.hpp"
#include "frame_loop.hpp"
#include "gbh_graphics.hpp"
#include "gtx_0x106C.hpp"
#include "map_0x370.hpp"
#include "net_hooks.hpp"
#include "settings.hpp"
#include "sprite.hpp"
#include "view.hpp"
#include <math.h>
#include <string.h>

namespace PortBloodEffects
{
namespace
{
// A splatter on the edge of the car the ped hit, a few drops thrown in from it: # a drop, the hit edge the top row.
const s32 kShapeW = 7, kShapeH = 7;
const char* const kShapes[] = {".####.."
                               "######."
                               ".####.#"
                               "..##..."
                               "..#..#."
                               "......."
                               "...#...",
                               "..###.."
                               ".#####."
                               "#.###.."
                               "..##..."
                               ".#.#..."
                               "...#..."
                               ".......",
                               ".#####."
                               "######."
                               ".##.##."
                               "..#..#."
                               "....#.."
                               "......."
                               "..#...."};
// The game's reds, dark to light: the blood pool's darkest (ParticleManager::SpawnBlood's last frame, from
// mDef112BaseSpriteIdx) and the blood splat's (code object sprite 4), the same in every style. A drop takes the one of
// the car's paint under it, so that it keeps the pre-rendered car's shading and highlights.
struct Red
{
    s16 mSprite; // < 0: the pool's
    u8 mColour;
};
const Red kReds[] = {{-1, 50}, {4, 44}, {4, 42}, {4, 41}, {4, 37}, {4, 35}};
const s32 kNumReds = sizeof(kReds) / sizeof(kReds[0]);
const s16 kPoolSprite = 191 + 5;
const s32 kBaseRed = 1, kLightStep = 32; // the paint's average shade, and a red lighter or darker every kLightStep
const u32 kAlpha = 0xB0; // drawn as a translucent sprite (Sprite::ComputeDrawFlags): the paint shows through
// A car's drops: a splatter adds those not there yet, past kMaxDrops over the oldest ones, so old blood wears off a
// drop at a time while new blood always shows.
const s32 kMaxDrops = 96;
const s32 kMaxCars = 32; // past them the car hit the longest ago is cleaned
const f64 kSamePed = 1.0; // seconds: the same ped hit again by the same car (or a network client's resimulated tick)
// A hit that leaves blood: hard enough to kill outright (Char::HandleCarImpact), a player from 0.3, any other ped from
// 0.2; a slower one, even one the game kills by, leaves none.
const s32 kHard = 0xCCC, kHardOnPlayer = 0x1333;

struct Splat
{
    u8 mShape;
    u8 mTurn; // quarter turns, then 4 more for mirrored
    u8 mX, mY; // its top left texel on the car's sprite
};

struct Drop
{
    u8 mX, mY; // the car's texel
    u8 mRed; // its kReds
};

struct Bloody
{
    const Car* mpCar;
    s16 mInstanceId;
    s16 mCarSprite; // the car's when hit: a wreck's is another
    u32 mLastPed;
    f64 mLastHit;
    s32 mHits;
    s32 mNumDrops;
    s32 mNextDrop; // the oldest, once full
    Drop mDrops[kMaxDrops];
};

Bloody sCars[kMaxCars];

const sprite_index* SpriteIndex(s32 type, s16 idx)
{
    return gGtx_0x106C->get_sprite_index(gGtx_0x106C->GetSpriteTrueIndex(type, idx));
}

bool Same(const Bloody& b, const Car* pCar)
{
    return b.mpCar == pCar && b.mInstanceId == pCar->mCarSprite->mInstanceId && b.mCarSprite == pCar->mCarSprite->mTypeSpriteIdx;
}

// A drop at (x, y) of a splat as turned (its shape square).
bool Pixel(const Splat& s, s32 x, s32 y)
{
    s32 tx = x, ty = y;
    switch (s.mTurn & 3)
    {
        case 1:
            tx = kShapeW - 1 - y;
            ty = x;
            break;
        case 2:
            tx = kShapeW - 1 - x;
            ty = kShapeH - 1 - y;
            break;
        case 3:
            tx = y;
            ty = kShapeH - 1 - x;
            break;
    }
    if (s.mTurn & 4)
    {
        tx = kShapeW - 1 - tx;
    }
    const char c = kShapes[s.mShape][ty * kShapeW + tx];
    return c == '#';
}

// Every drop on the car's paint, not on the road beside it.
bool Fits(const sprite_index* pCar, const Splat& s)
{
    if (s.mX + kShapeW > pCar->mWidth || s.mY + kShapeH > pCar->mHeight)
    {
        return false;
    }
    for (s32 y = 0; y < kShapeH; y++)
    {
        for (s32 x = 0; x < kShapeW; x++)
        {
            if (Pixel(s, x, y) && !pCar->mpData[(s.mY + y) * 256 + s.mX + x])
            {
                return false;
            }
        }
    }
    return true;
}

// Where the ped was hit, then a texel at a time toward the car's middle, the first place the splat fits.
bool Place(const sprite_index* pCar, s32 hitX, s32 hitY, Splat* pSplat)
{
    const s32 x0 = hitX - kShapeW / 2, y0 = hitY - kShapeH / 2;
    const s32 dx = (pCar->mWidth - kShapeW) / 2 - x0, dy = (pCar->mHeight - kShapeH) / 2 - y0;
    const s32 adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    const s32 steps = adx > ady ? adx : ady;
    for (s32 i = 0; i <= steps; i++)
    {
        const s32 x = steps ? x0 + dx * i / steps : x0;
        const s32 y = steps ? y0 + dy * i / steps : y0;
        if (x < 0 || y < 0)
        {
            continue;
        }
        pSplat->mX = static_cast<u8>(x);
        pSplat->mY = static_cast<u8>(y);
        if (Fits(pCar, *pSplat))
        {
            return true;
        }
    }
    return false;
}

// Tyres through a pool of blood (a dead ped's, ParticleManager::SpawnBlood, as long as the game shows it) leave a short
// red track: the game's own medium red skid (the skid objects of a surface 1 no surface has), laid end to end, its frames
// from the second (a tyre carries little blood) to a few drops as it runs dry.
const s32 kRedSkid = objects::medium_red_skid_121;
const s32 kMaxPools = 32;
const f64 kPoolSeconds = 800 / 30.0; // its particle's 800 ticks
const f32 kTrack = 0.75f; // blocks of track a wheel leaves
const f32 kMark = 0.25f; // the skid's length, 16 texels
const s32 kMaxMarks = 256;
const f64 kMarkSeconds = 20.0, kDrySeconds = 2.0; // a mark stays, then dries a frame every kDrySeconds
const s32 kMaxTyres = 16;
const u32 kTrackAlpha = 0x90;
const u32 kPrintAlpha = 0xB0;

struct BloodPool
{
    f32 mX, mY;
    f64 mBorn;
};

struct Mark
{
    f32 mX, mY, mZ, mAngle; // its middle, and its length's angle on the ground
    s32 mFrame; // 1 fresh to 3 drops
    s32 mLayer; // the car's (PortView::LayerOf)
    f64 mBorn;
};

struct Tyres
{
    const Car* mpCar;
    s16 mInstanceId;
    f32 mX[4], mY[4]; // each wheel at its last mark
    f32 mLeft[4]; // blocks of track it still has
    f32 mWasX[4], mWasY[4]; // each wheel when last drawn
    f64 mSeen;
};

BloodPool sPools[kMaxPools];
s32 sNextPool;
Mark sMarks[kMaxMarks];
s32 sNextMark;
// The layers with marks, prints or stains still to draw, a bit each.
u32 sLayersUsed;

Tyres sTyres[kMaxTyres];

// The car's wheels on the ground, as CarPhysics::UpdateWheelSkidEffects lays its skids: rear left, rear right, front
// right, front left.
void Wheels(const Car* pCar, const Sprite* pSprite, f32* pX, f32* pY)
{
    const CarInfo_2C* pInfo = gCarInfo_808->GetInfoAtIdx(const_cast<Car*>(pCar)->GetCarModelForPhysics());
    const Fix16 hw = pCar->GetCarWidth() * Fix16(7) / Fix16(16);
    const Fix16 rear = pCar->ApplyScale(pInfo->mRearWheelOffset), front = pCar->ApplyScale(pInfo->mFrontWheelOffset);
    const Fix16 xs[4] = {-hw, hw, hw, -hw};
    const Fix16 ys[4] = {rear, rear, front, front};
    for (s32 i = 0; i < 4; i++)
    {
        Fix16_Point p(xs[i], ys[i]);
        p.RotateByAngle(pSprite->mRotation);
        pX[i] = (pSprite->mXy.x + p.x).ToFloat();
        pY[i] = (pSprite->mXy.y + p.y).ToFloat();
    }
}

// A red pixel of the pool once spread out, its last frame (Particle_4C::UpdateStaticAnim_state_39: a frame every 4
// ticks, unturned, centred on it): the car that kills the ped is long past it.
bool InPool(const BloodPool& p, f64 age, f32 x, f32 y)
{
    const s32 frame = 5;
    if (age < frame * 4 / 30.0)
    {
        return false;
    }
    const sprite_index* pIndex =
        SpriteIndex(sprite_types_enum::code_obj2_8, static_cast<s16>(gObjectDefinitions->mDef112BaseSpriteIdx + 191 + frame));
    const s32 tx = static_cast<s32>(floorf((x - p.mX) * 64.0f + pIndex->mWidth / 2.0f));
    const s32 ty = static_cast<s32>(floorf((y - p.mY) * 64.0f + pIndex->mHeight / 2.0f));
    return tx >= 0 && tx < pIndex->mWidth && ty >= 0 && ty < pIndex->mHeight && pIndex->mpData[ty * 256 + tx] != 0;
}

// The car's wheels that rolled over a pool since the last frame start a track, and those with track left lay a mark
// every kMark blocks.
void LayTracks(const Car* pCar, const Sprite* pSprite)
{
    const f64 now = PortFrameLoop::WorldSeconds();
    const f32 cx = pSprite->mXy.x.ToFloat(), cy = pSprite->mXy.y.ToFloat();
    bool nearPool = false;
    for (s32 i = 0; i < kMaxPools && !nearPool; i++)
    {
        nearPool = now - sPools[i].mBorn < kPoolSeconds && fabsf(sPools[i].mX - cx) < 2.0f && fabsf(sPools[i].mY - cy) < 2.0f;
    }
    Tyres* pT = NULL;
    for (s32 i = 0; i < kMaxTyres && !pT; i++)
    {
        if (sTyres[i].mpCar == pCar && sTyres[i].mInstanceId == pSprite->mInstanceId)
        {
            pT = &sTyres[i];
        }
    }
    f32 wx[4], wy[4];
    if (!pT && nearPool)
    {
        // A free one, or one whose tracks are dry or whose car is gone
        for (s32 k = 0; k < kMaxTyres && !pT; k++)
        {
            const Tyres& t = sTyres[k];
            if (!t.mpCar || t.mLeft[0] + t.mLeft[1] + t.mLeft[2] + t.mLeft[3] <= 0.0f || now - t.mSeen > 1.0)
            {
                pT = &sTyres[k];
            }
        }
        if (pT)
        {
            pT->mpCar = pCar;
            pT->mInstanceId = pSprite->mInstanceId;
            pT->mSeen = 0.0;
            for (s32 k = 0; k < 4; k++)
            {
                pT->mLeft[k] = 0.0f;
            }
        }
    }
    if (!pT)
    {
        return;
    }
    Wheels(pCar, pSprite, wx, wy);
    if (now - pT->mSeen > 0.2)
    {
        memcpy(pT->mWasX, wx, sizeof(wx));
        memcpy(pT->mWasY, wy, sizeof(wy));
    }
    pT->mSeen = now;
    for (s32 w = 0; w < 4 && nearPool; w++)
    {
        // Along its way since the last frame, a texel at a time: a fast wheel doesn't jump over a pool.
        const f32 dx = wx[w] - pT->mWasX[w], dy = wy[w] - pT->mWasY[w];
        const s32 steps = fabsf(dx) + fabsf(dy) < 1.0f ? static_cast<s32>((fabsf(dx) + fabsf(dy)) * 64.0f) + 1 : 1;
        // Its track starts at the last point in a pool: over the pool's edge, where it leaves it.
        s32 last = 0;
        for (s32 i = 0; i < kMaxPools; i++)
        {
            const f64 age = now - sPools[i].mBorn;
            if (age >= kPoolSeconds || fabsf(sPools[i].mX - wx[w]) > 1.0f + fabsf(dx) || fabsf(sPools[i].mY - wy[w]) > 1.0f + fabsf(dy))
            {
                continue;
            }
            for (s32 k = steps; k > last; k--)
            {
                if (InPool(sPools[i], age, wx[w] - dx * (steps - k) / steps, wy[w] - dy * (steps - k) / steps))
                {
                    last = k;
                }
            }
        }
        if (last > 0)
        {
            pT->mX[w] = wx[w] - dx * (steps - last) / steps;
            pT->mY[w] = wy[w] - dy * (steps - last) / steps;
            pT->mLeft[w] = kTrack;
        }
    }
    for (s32 w = 0; w < 4; w++)
    {
        pT->mWasX[w] = wx[w];
        pT->mWasY[w] = wy[w];
    }
    const f32 z = pSprite->mZpos.ToFloat();
    const s32 layer = PortView::LayerOf(pSprite);
    for (s32 w = 0; w < 4; w++)
    {
        const f32 dx = wx[w] - pT->mX[w], dy = wy[w] - pT->mY[w];
        const f32 len = sqrtf(dx * dx + dy * dy);
        if (pT->mLeft[w] <= 0.0f || len < kMark)
        {
            continue;
        }
        if (len > 1.0f) // a jump (a respawn, a teleport)
        {
            pT->mLeft[w] = 0.0f;
        }
        // Marks end to end along the way, from the last one's end.
        f32 x = pT->mX[w], y = pT->mY[w];
        while (pT->mLeft[w] > 0.0f && (wx[w] - x) * (wx[w] - x) + (wy[w] - y) * (wy[w] - y) >= kMark * kMark)
        {
            Mark& m = sMarks[sNextMark];
            sNextMark = (sNextMark + 1) % kMaxMarks;
            m.mX = x + dx / len * kMark * 0.5f;
            m.mY = y + dy / len * kMark * 0.5f;
            m.mZ = z;
            m.mLayer = layer;
            sLayersUsed |= 1u << layer;
            m.mAngle = atan2f(dy, dx);
            m.mFrame = 1 + static_cast<s32>((kTrack - pT->mLeft[w]) * 3 / kTrack);
            m.mBorn = now;
            pT->mLeft[w] -= kMark;
            x += dx / len * kMark;
            y += dy / len * kMark;
        }
        pT->mX[w] = x;
        pT->mY[w] = y;
    }
}

u32 Hash(u32 a, u32 b)
{
    u32 h = a * 0x9E3779B1u ^ b * 0x85EBCA77u;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 13;
    return h;
}
// Peds' feet through a pool of blood leave a few prints: one a footstep, as sound_obj::ProcessPed plays it (frames 1
// and 5 of the walk, run or punch cycle, moving), pointing where it faces (aims), left and right of it.
const s32 kMaxPrints = 256;
const s32 kMaxWalkers = 16;
const s32 kPrintSteps = 4; // steps a wet foot prints
const f32 kFootSide = 2.0f / 64.0f; // a foot off the body's middle
const f32 kStride = 4.0f / 64.0f;
const s32 kFootW = 3, kFootL = 5; // the left shoe's sole and heel, toes on the first row
const char kFoot[] = ".##"
                     "###"
                     "##."
                     "..."
                     "##.";

struct Print
{
    f32 mX, mY, mZ, mAngle; // its middle, and the foot's angle on the ground
    s32 mSide; // 1 the left foot, -1 the right
    s32 mStep; // 0 the first out of the pool
    s32 mLayer; // the ped's (PortView::LayerOf)
    f64 mBorn;
};

struct Walker
{
    const Char* mpChar;
    s16 mInstanceId;
    s32 mFrame; // the cycle's frame last drawn, -1 not walking
    s32 mLeft; // prints its feet still leave
    f32 mX, mY; // at its last print
    f64 mSeen;
};

// A bullet's blood burst (ParticleManager::EmitBloodBurst, 6 drops of def112 sprite 16 thrown off the ped): one drop
// in 3 by its particle's number leaves a stain where it lands, its sprite's shape broken up and turned to its way.
const s32 kMaxStains = 128;
const s16 kDropSprite = 16;

struct Stain
{
    f32 mX, mY, mZ, mAngle; // where the drop landed, and the angle it flew at
    s32 mLayer; // the one drawn after the block it lies on
    u32 mId;
    f64 mBorn;
};

Stain sStains[kMaxStains];
s32 sNextStain;
Print sPrints[kMaxPrints];
s32 sNextPrint;
Walker sWalkers[kMaxWalkers];

// Each red's texel in its sprite: a quad's UVs all on one texel's centre take its colour alone.
bool RedTexel(s32 k, STexture** ppTexture, f32* pU, f32* pV)
{
    const s16 sprite =
        kReds[k].mSprite < 0 ? static_cast<s16>(gObjectDefinitions->mDef112BaseSpriteIdx + kPoolSprite) : kReds[k].mSprite;
    const sprite_index* pIndex = SpriteIndex(sprite_types_enum::code_obj2_8, sprite);
    *ppTexture = gTextureCache_15D8->GetSpriteTexture(sprite_types_enum::code_obj2_8, sprite, palette_types_enum::sprites_2, 0);
    for (s32 i = 0; i < pIndex->mWidth * pIndex->mHeight; i++)
    {
        if (pIndex->mpData[(i / pIndex->mWidth) * 256 + i % pIndex->mWidth] == kReds[k].mColour)
        {
            *pU = i % pIndex->mWidth + 0.5f;
            *pV = i / pIndex->mWidth + 0.5f;
            return true;
        }
    }
    return false;
}

// The camera's projection, as the game projects a sprite's corner.
struct View
{
    f32 mScale, mX, mY, mZ, mCentreX, mCentreY, mW, mH;
};

f32 Rhw(const View& v, f32 z)
{
    return 1.0f / (v.mZ + (8.0f - z));
}

// A ground point at rhw: the screen's in out, the world's in out[4].
void GroundVert(const View& v, f32 rhw, f32 wx, f32 wy, f32 z, Vert* out)
{
    out->x = v.mScale * (wx - v.mX) * rhw + v.mCentreX;
    out->y = v.mScale * (wy - v.mY) * rhw + v.mCentreY;
    out->z = rhw;
    out->w = rhw;
    out->spec = 0;
    out[4] = *out;
    out[4].x = wx;
    out[4].y = wy;
    out[4].z = z;
}

// Off the screen by more than a block, for a mark, print or stain whose quads are all within a block of (x, y).
bool OffScreen(const View& v, f32 rhw, f32 x, f32 y)
{
    const f32 sx = v.mScale * (x - v.mX) * rhw + v.mCentreX, sy = v.mScale * (y - v.mY) * rhw + v.mCentreY;
    const f32 block = fabsf(v.mScale * rhw);
    return sx < -block || sx > v.mW + block || sy < -block || sy > v.mH + block;
}
} // namespace

void Hit(Car* pCar, Char* pChar, const Fix16_Point& impact)
{
    if (gPortNoDraw || !pCar || !pChar || !pChar->mpPed || !pChar->mSpritePtr || !pCar->mCarSprite || !gGtx_0x106C)
    {
        return;
    }
    Ped* pPed = pChar->mpPed;
    const bool hard = pPed->mInvulnerability <= 0 &&
        impact.GetLength_41E260().mValue >= (pPed->mPedType == ped_type::player_2 && pCar->mPedType != ped_type::player_2 ? kHardOnPlayer : kHard);
    if (!hard)
    {
        return;
    }

    const f64 now = PortFrameLoop::WorldSeconds();
    Bloody* pB = NULL;
    Bloody* pOldest = &sCars[0];
    for (s32 i = 0; i < kMaxCars; i++)
    {
        if (Same(sCars[i], pCar))
        {
            pB = &sCars[i];
            break;
        }
        if (!sCars[i].mpCar || (pOldest->mpCar && sCars[i].mLastHit < pOldest->mLastHit))
        {
            pOldest = &sCars[i];
        }
    }
    if (pB && pB->mLastPed == pPed->mId && now - pB->mLastHit < kSamePed)
    {
        return;
    }
    if (!pB)
    {
        pB = pOldest;
        pB->mpCar = pCar;
        pB->mInstanceId = pCar->mCarSprite->mInstanceId;
        pB->mCarSprite = pCar->mCarSprite->mTypeSpriteIdx;
        pB->mHits = 0;
        pB->mNumDrops = 0;
        pB->mNextDrop = 0;
    }
    pB->mLastPed = pPed->mId;
    pB->mLastHit = now;

    // The ped in the car's sprite, in texels: its offset turned back by the car's angle (SpriteShape's corners).
    const Sprite* pSprite = pCar->mCarSprite;
    const sprite_index* pCarIndex = SpriteIndex(pSprite->mSpriteTypeEnum, pSprite->mTypeSpriteIdx);
    const Fix16 dx = pChar->mSpritePtr->mXy.x - pSprite->mXy.x;
    const Fix16 dy = pChar->mSpritePtr->mXy.y - pSprite->mXy.y;
    const Fix16 sin = Ang16::sine(pSprite->mRotation);
    const Fix16 cos = Ang16::cosine(pSprite->mRotation);
    const s32 hitX = (dx * cos - dy * sin).mValue / 256 + pCarIndex->mWidth / 2; // 64 texels a block
    const s32 hitY = (dx * sin + dy * cos).mValue / 256 + pCarIndex->mHeight / 2;

    // The hit edge on top: the nearest of the four, the drops thrown in from it.
    const s32 ex = hitX - pCarIndex->mWidth / 2, ey = hitY - pCarIndex->mHeight / 2;
    const bool side = (ex < 0 ? -ex : ex) * pCarIndex->mHeight > (ey < 0 ? -ey : ey) * pCarIndex->mWidth;
    const u32 h = Hash(static_cast<u16>(pSprite->mInstanceId), pPed->mId + pB->mHits++);
    Splat splat;
    splat.mShape = static_cast<u8>(h % (sizeof(kShapes) / sizeof(kShapes[0])));
    splat.mTurn = static_cast<u8>((side ? (ex < 0 ? 1 : 3) : (ey < 0 ? 0 : 2)) | (h & 4));
    if (!Place(pCarIndex, hitX, hitY, &splat))
    {
        return;
    }
    // The paint's light under each drop, then the reds around kBaseRed by how much lighter or darker than its average.
    const u8* pPal = gGtx_0x106C->GetPalData(gGtx_0x106C->get_phys_pal(pSprite->GetTruePalette()));
    s32 light[kShapeH][kShapeW];
    s32 sum = 0, n = 0;
    for (s32 y = 0; y < kShapeH; y++)
    {
        for (s32 x = 0; x < kShapeW; x++)
        {
            // BGRA, a page's 64 palettes side by side
            const u8* bgra = pPal + 256 * pCarIndex->mpData[(splat.mY + y) * 256 + splat.mX + x];
            light[y][x] = (bgra[2] * 3 + bgra[1] * 6 + bgra[0]) / 10;
            if (Pixel(splat, x, y))
            {
                sum += light[y][x];
                n++;
            }
        }
    }
    // Its drops not on the car yet.
    for (s32 y = 0; y < kShapeH; y++)
    {
        for (s32 x = 0; x < kShapeW; x++)
        {
            const u8 cx = static_cast<u8>(splat.mX + x), cy = static_cast<u8>(splat.mY + y);
            s32 i = 0;
            while (i < pB->mNumDrops && (pB->mDrops[i].mX != cx || pB->mDrops[i].mY != cy))
            {
                i++;
            }
            if (Pixel(splat, x, y) && i == pB->mNumDrops)
            {
                const s32 d = light[y][x] - sum / n;
                const s32 red = kBaseRed + (d < 0 ? -((-d + kLightStep / 2) / kLightStep) : (d + kLightStep / 2) / kLightStep);
                const Drop drop = {cx, cy, static_cast<u8>(red < 0 ? 0 : (red >= kNumReds ? kNumReds - 1 : red))};
                if (pB->mNumDrops < kMaxDrops)
                {
                    pB->mDrops[pB->mNumDrops++] = drop;
                }
                else
                {
                    pB->mDrops[pB->mNextDrop] = drop;
                    pB->mNextDrop = (pB->mNextDrop + 1) % kMaxDrops;
                }
            }
        }
    }
}

void Clean(Car* pCar)
{
    for (s32 i = 0; i < kMaxCars; i++)
    {
        if (sCars[i].mpCar == pCar)
        {
            sCars[i].mpCar = NULL;
        }
    }
}

void Pool(Fix16 x, Fix16 y)
{
    if (gPortNoDraw)
    {
        return;
    }
    // A network client's resimulated tick brings it again.
    for (s32 i = 0; i < kMaxPools; i++)
    {
        if (fabsf(sPools[i].mX - x.ToFloat()) < 0.05f && fabsf(sPools[i].mY - y.ToFloat()) < 0.05f &&
            PortFrameLoop::WorldSeconds() - sPools[i].mBorn < kPoolSeconds)
        {
            return;
        }
    }
    BloodPool& p = sPools[sNextPool];
    sNextPool = (sNextPool + 1) % kMaxPools;
    p.mX = x.ToFloat();
    p.mY = y.ToFloat();
    p.mBorn = PortFrameLoop::WorldSeconds();
}

void Feet(Sprite* pSprite)
{
    Char* pChar = pSprite->AsCharB4();
    if (!PortSettings::BloodEffects() || !bDo_blood || !pChar || pSprite->mZoom != 0 || !gObjectDefinitions)
    {
        return;
    }
    const f64 now = PortFrameLoop::WorldSeconds();
    const f32 x = pSprite->mXy.x.ToFloat(), y = pSprite->mXy.y.ToFloat();
    const Ang16 legs = pSprite->mRotation;
    Fix16_Point foot(Fix16(kFootSide), Fix16(0));
    foot.RotateByAngle(legs);
    const f32 fx = foot.x.ToFloat(), fy = foot.y.ToFloat();
    // Wet on the red under its middle or where its feet reach in a stride, kStride either way.
    const f32 sx = fx * kStride / kFootSide, sy = fy * kStride / kFootSide;
    const f32 px[5] = {x, x + sx, x - sx, x + sy, x - sy}, py[5] = {y, y + sy, y - sy, y - sx, y + sx};
    bool wet = false;
    for (s32 i = 0; i < kMaxPools && !wet; i++)
    {
        const f64 age = now - sPools[i].mBorn;
        for (s32 k = 0; k < 5 && !wet && age < kPoolSeconds && fabsf(sPools[i].mX - x) < 0.5f && fabsf(sPools[i].mY - y) < 0.5f; k++)
        {
            wet = InPool(sPools[i], age, px[k], py[k]);
        }
    }
    Walker* pW = NULL;
    for (s32 i = 0; i < kMaxWalkers && !pW; i++)
    {
        if (sWalkers[i].mpChar == pChar && sWalkers[i].mInstanceId == pSprite->mInstanceId)
        {
            pW = &sWalkers[i];
        }
    }
    for (s32 i = 0; i < kMaxWalkers && !pW && wet; i++)
    {
        if (sWalkers[i].mLeft <= 0 || now - sWalkers[i].mSeen > 1.0)
        {
            pW = &sWalkers[i];
            pW->mpChar = pChar;
            pW->mInstanceId = pSprite->mInstanceId;
            pW->mFrame = -1;
            pW->mX = pW->mY = -1.0f;
        }
    }
    if (!pW)
    {
        return;
    }
    pW->mSeen = now;
    if (wet)
    {
        pW->mLeft = kPrintSteps;
    }
    const s32 anim = pChar->mAnimationState;
    const s32 frame = pChar->mAnimationFrame;
    const bool walking = (anim == Char_Anim_state::Walking_0 || anim == Char_Anim_state::Running_1 ||
                          anim == Char_Anim_state::Punching_4) && pChar->get_velocity() > Fix16(0);
    // None on the spot, running into a wall.
    const bool moved = fabsf(x - pW->mX) + fabsf(y - pW->mY) > kFootSide * 2.0f;
    if (walking && (frame == 1 || frame == 5) && frame != pW->mFrame && pW->mLeft > 0 && moved)
    {
        const s32 side = frame == 1 ? 1 : -1;
        Fix16_Point ahead(Fix16(0), Fix16(1));
        ahead.RotateByAngle(legs);
        Print& pr = sPrints[sNextPrint];
        sNextPrint = (sNextPrint + 1) % kMaxPrints;
        pr.mX = x + side * fx;
        pr.mY = y + side * fy;
        pr.mZ = pSprite->mZpos.ToFloat();
        pr.mLayer = PortView::LayerOf(pSprite);
        sLayersUsed |= 1u << pr.mLayer;
        pr.mAngle = atan2f(ahead.y.ToFloat(), ahead.x.ToFloat());
        pr.mSide = side;
        pr.mStep = kPrintSteps - pW->mLeft;
        pr.mBorn = now;
        pW->mLeft--;
        pW->mX = x;
        pW->mY = y;
    }
    pW->mFrame = walking ? frame : -1;
}

void Spatter(const Sprite* pDrop, s32 id, Fix16 slowX, Fix16 slowY)
{
    if (gPortNoDraw || id % 3 != 0 || !gMap_0x370 || !pDrop)
    {
        return;
    }
    // It falls back to the height it left the ped at: it stays on a slope there, or on a flat floor at that height, not in
    // a wall nor past a ledge or a step.
    const f32 x = pDrop->mXy.x.ToFloat(), y = pDrop->mXy.y.ToFloat(), z = pDrop->mZpos.ToFloat();
    const s32 bx = static_cast<s32>(x), by = static_cast<s32>(y), bz = static_cast<s32>(z + 0.1f);
    if (bx < 0 || bx > 255 || by < 0 || by > 255 || bz < 1 || bz > 7)
    {
        return;
    }
    const gmp_block_info* pIn = gMap_0x370->GetBlockOrNull(static_cast<u8>(bx), static_cast<u8>(by), static_cast<u8>(bz));
    const gmp_block_info* pUnder = gMap_0x370->GetBlockOrNull(static_cast<u8>(bx), static_cast<u8>(by), static_cast<u8>(bz - 1));
    const bool ramp = pIn && !IS_AIR_TYPE(pIn->mSlopeType) && IS_GRADIENT_SLOPE(pIn->mSlopeType);
    const bool floor = (!pIn || IS_AIR_TYPE(pIn->mSlopeType)) && pUnder && !IS_AIR_TYPE(pUnder->mSlopeType) &&
        !IS_GRADIENT_SLOPE(pUnder->mSlopeType) && fabsf(z - bz) < 0.1f;
    if (!ramp && !floor)
    {
        return;
    }
    // A network client's resimulated tick brings it again.
    for (s32 i = 0; i < kMaxStains; i++)
    {
        if (sStains[i].mId == static_cast<u32>(id) && fabsf(sStains[i].mX - x) < 0.05f && fabsf(sStains[i].mY - y) < 0.05f)
        {
            return;
        }
    }
    Stain& st = sStains[sNextStain];
    sNextStain = (sNextStain + 1) % kMaxStains;
    st.mX = x;
    st.mY = y;
    st.mZ = z;
    st.mLayer = ramp && bz < 7 ? bz + 1 : bz;
    sLayersUsed |= 1u << st.mLayer;
    // Its slowing down is against its way.
    st.mAngle = atan2f(-slowY.ToFloat(), -slowX.ToFloat());
    st.mId = static_cast<u32>(id);
    st.mBorn = PortFrameLoop::WorldSeconds();
}

static s32 sGroundLayer = -1;

void GroundLayer(s32 layer)
{
    sGroundLayer = layer;
}

void DrawGround()
{
    const s32 layer = sGroundLayer;
    sGroundLayer = -1;
    if (layer < 0 || !PortSettings::BloodEffects() || !bDo_blood || !gObjectDefinitions || !gViewCamera ||
        !(sLayersUsed & 1u << layer))
    {
        return;
    }
    const f64 now = PortFrameLoop::WorldSeconds();
    const Camera* pCam = gViewCamera;
    // Whether an entry on this layer is still to be drawn, now or later: else the layer is left out until one is laid.
    bool live = false;
    const View view = {pCam->mScreenScale.x.ToFloat(),
                       pCam->mCurPos.mX.ToFloat(),
                       pCam->mCurPos.mY.ToFloat(),
                       pCam->mCurPos.mZ.ToFloat(),
                       static_cast<f32>(pCam->mScreenPxCenterX),
                       static_cast<f32>(pCam->mScreenPxCenterY),
                       static_cast<f32>(pCam->mScreenPxWidth),
                       static_cast<f32>(pCam->mScreenPxHeight)};
    const ObjectDefinition* pDef = gObjectDefinitions->GetObjectDefinition(kRedSkid);
    const sprite_index* pIndex = NULL;
    STexture* pTexture = NULL;
    s32 cached = 0;
    // A frame at a time, so that the marks of one texture are drawn at once.
    for (s32 n = 0; n < 3 * kMaxMarks; n++)
    {
        const Mark& m = sMarks[n % kMaxMarks];
        // Drawn with the sprites of its layer.
        if (m.mBorn <= 0.0 || m.mLayer != layer)
        {
            continue;
        }
        const f64 age = now - m.mBorn;
        const s32 dry = age < kMarkSeconds ? 0 : static_cast<s32>((age - kMarkSeconds) / kDrySeconds) + 1;
        const s32 frame = m.mFrame + dry;
        live = live || frame <= 3 || age < 0.0;
        if (frame != 1 + n / kMaxMarks || age < 0.0)
        {
            continue;
        }
        const f32 z = (static_cast<s32>(m.mZ * 64.0f + 0.5f)) / 64.0f;
        const f32 rhw = Rhw(view, z);
        if (OffScreen(view, rhw, m.mX, m.mY))
        {
            continue;
        }
        if (frame != cached)
        {
            const s16 sprite = static_cast<s16>(pDef->mBaseSpriteIdx + frame);
            pIndex = SpriteIndex(pDef->mSpriteType, sprite);
            pTexture = gTextureCache_15D8->GetSpriteTexture(pDef->mSpriteType, sprite, palette_types_enum::sprites_2, 0);
            cached = frame;
        }
        // As the game draws a skid object: its sprite's length along the track, centred on the mark, 64 texels a block.
        const f32 hw = pIndex->mWidth / 128.0f, hl = pIndex->mHeight / 128.0f;
        const f32 ax = cosf(m.mAngle), ay = sinf(m.mAngle);
        const f32 kx[4] = {-hw, hw, hw, -hw}, ky[4] = {-hl, -hl, hl, hl};
        const f32 u[4] = {0.3f, pIndex->mWidth - 0.3f, pIndex->mWidth - 0.3f, 0.3f};
        const f32 v[4] = {0.3f, 0.3f, pIndex->mHeight - 0.3f, pIndex->mHeight - 0.3f};
        Vert verts[8];
        for (s32 i = 0; i < 4; i++)
        {
            // Its length (sprite y) along the track's angle
            const f32 wx = m.mX + ky[i] * ax - kx[i] * ay, wy = m.mY + ky[i] * ay + kx[i] * ax;
            Vert& out = verts[i];
            out.x = view.mScale * (wx - view.mX) * rhw + view.mCentreX;
            out.y = view.mScale * (wy - view.mY) * rhw + view.mCentreY;
            out.z = rhw;
            out.w = rhw;
            out.diff = kTrackAlpha << 24 | 0xFFFFFFu;
            out.spec = 0;
            out.u = u[i];
            out.v = v[i];
            verts[i + 4] = out;
            verts[i + 4].x = wx;
            verts[i + 4].y = wy;
            verts[i + 4].z = z;
        }
        pgbh_DrawQuad(gLightingDrawFlag | 0x2180u, pTexture, verts, 255);
    }

    // Footprints, a quad a texel of kFoot in the pool's darkest red, fewer of them step after step and drying.
    STexture* pRed;
    f32 ru, rv;
    if (!RedTexel(0, &pRed, &ru, &rv))
    {
        return;
    }
    for (s32 n = 0; n < kMaxPrints; n++)
    {
        const Print& pr = sPrints[n];
        if (pr.mBorn <= 0.0 || pr.mLayer != layer)
        {
            continue;
        }
        const f64 age = now - pr.mBorn;
        const s32 dry = age < kMarkSeconds ? 0 : static_cast<s32>((age - kMarkSeconds) / kDrySeconds) + 1;
        // Out of 16, the texels kept: from 12 down to 4 along the steps, 4 fewer each time it dries.
        const s32 keep = 12 - 8 * pr.mStep / (kPrintSteps - 1) - 4 * dry;
        live = live || keep > 0 || age < 0.0;
        if (age < 0.0 || keep <= 0)
        {
            continue;
        }
        const f32 z = (static_cast<s32>(pr.mZ * 64.0f + 0.5f)) / 64.0f;
        const f32 rhw = Rhw(view, z);
        if (OffScreen(view, rhw, pr.mX, pr.mY))
        {
            continue;
        }
        const f32 ax = cosf(pr.mAngle), ay = sinf(pr.mAngle);
        for (s32 ty = 0; ty < kFootL; ty++)
        {
            for (s32 tx = 0; tx < kFootW; tx++)
            {
                // The left foot's shape mirrored for the right one; the toes ahead.
                if (kFoot[(kFootL - 1 - ty) * kFootW + (pr.mSide > 0 ? tx : kFootW - 1 - tx)] != '#' ||
                    static_cast<s32>(Hash(static_cast<u32>(n), ty * kFootW + tx) % 16) >= keep)
                {
                    continue;
                }
                Vert verts[8];
                for (s32 i = 0; i < 4; i++)
                {
                    const f32 lx = (tx + (i == 1 || i == 2) - kFootW / 2.0f) / 64.0f;
                    const f32 ly = (ty + (i >= 2) - kFootL / 2.0f) / 64.0f;
                    GroundVert(view, rhw, pr.mX + ly * ax - lx * ay, pr.mY + ly * ay + lx * ax, z, &verts[i]);
                    verts[i].diff = kPrintAlpha << 24 | 0xC0C0C0u;
                    verts[i].u = ru;
                    verts[i].v = rv;
                }
                pgbh_DrawQuad(gLightingDrawFlag | 0x2180u, pRed, verts, 255);
            }
        }
    }

    // Stains, a quad a texel of the drop's sprite, each a texel of the grown pool's sprite as the pool is drawn (opaque,
    // lit): a few drops of the same blood. Fewer as they dry.
    const s16 poolSprite = static_cast<s16>(gObjectDefinitions->mDef112BaseSpriteIdx + kPoolSprite);
    const sprite_index* pPool = SpriteIndex(sprite_types_enum::code_obj2_8, poolSprite);
    STexture* pPoolTexture = gTextureCache_15D8->GetSpriteTexture(sprite_types_enum::code_obj2_8, poolSprite, palette_types_enum::sprites_2, 0);
    const sprite_index* pDrop = SpriteIndex(sprite_types_enum::code_obj2_8, static_cast<s16>(gObjectDefinitions->mDef112BaseSpriteIdx + kDropSprite));
    for (s32 n = 0; n < kMaxStains; n++)
    {
        const Stain& st = sStains[n];
        if (st.mBorn <= 0.0 || st.mLayer != layer)
        {
            continue;
        }
        const f64 age = now - st.mBorn;
        const s32 dry = age < kMarkSeconds ? 0 : static_cast<s32>((age - kMarkSeconds) / kDrySeconds) + 1;
        // Out of 16, the texels kept.
        const s32 keep = 8 - 2 * dry;
        live = live || keep > 0 || age < 0.0;
        if (age < 0.0 || keep <= 0)
        {
            continue;
        }
        const f32 z = (static_cast<s32>(st.mZ * 64.0f + 0.5f)) / 64.0f;
        const f32 rhw = Rhw(view, z);
        if (OffScreen(view, rhw, st.mX, st.mY))
        {
            continue;
        }
        const f32 ax = cosf(st.mAngle), ay = sinf(st.mAngle);
        // Its piece of the pool, around the middle.
        const u32 hp = Hash(st.mId, 0xB100D);
        const s32 px = pPool->mWidth / 2 - pDrop->mWidth / 2 + static_cast<s32>(hp % 7) - 3;
        const s32 py = pPool->mHeight / 2 - pDrop->mHeight / 2 + static_cast<s32>((hp >> 4) % 7) - 3;
        for (s32 ty = 0; ty < pDrop->mHeight; ty++)
        {
            for (s32 tx = 0; tx < pDrop->mWidth; tx++)
            {
                const u32 h = Hash(st.mId, ty * pDrop->mWidth + tx);
                const s32 ux = px + tx, uy = py + ty;
                if (!pDrop->mpData[ty * 256 + tx] || static_cast<s32>(h % 16) >= keep || ux < 0 || uy < 0 ||
                    ux >= pPool->mWidth || uy >= pPool->mHeight || !pPool->mpData[uy * 256 + ux])
                {
                    continue;
                }
                Vert verts[8];
                for (s32 i = 0; i < 4; i++)
                {
                    // The sprite's rows along its way
                    const f32 lx = (tx + (i == 1 || i == 2) - pDrop->mWidth / 2.0f) / 64.0f;
                    const f32 ly = (ty + (i >= 2) - pDrop->mHeight / 2.0f) / 64.0f;
                    GroundVert(view, rhw, st.mX + ly * ax - lx * ay, st.mY + ly * ay + lx * ax, z, &verts[i]);
                    verts[i].diff = 0xFFFFFFFFu;
                    verts[i].u = ux + 0.5f;
                    verts[i].v = uy + 0.5f;
                }
                pgbh_DrawQuad(gLightingDrawFlag | 0x80u, pPoolTexture, verts, 255);
            }
        }
    }
    if (!live)
    {
        sLayersUsed &= ~(1u << layer);
    }
}

void Draw(Sprite* pCarSprite)
{
    Car* pCar = pCarSprite->AsCar();
    if (!PortSettings::BloodEffects() || !bDo_blood || !pCar || pCarSprite->mZoom != 0 || !gObjectDefinitions)
    {
        return;
    }
    if (gCarInfo_808 && !pCar->IsTrainModel())
    {
        LayTracks(pCar, pCarSprite);
    }
    const Bloody* pB = NULL;
    for (s32 i = 0; i < kMaxCars && !pB; i++)
    {
        if (Same(sCars[i], pCar))
        {
            pB = &sCars[i];
        }
    }
    if (!pB)
    {
        return;
    }

    STexture* pTextures[kNumReds];
    f32 cu[kNumReds], cv[kNumReds];
    for (s32 k = 0; k < kNumReds; k++)
    {
        cu[k] = -1.0f;
        RedTexel(k, &pTextures[k], &cu[k], &cv[k]);
    }
    const u32 flags = (pCarSprite->ComputeDrawFlags() & ~0x2380u) | 0x2180u; // blend mode 1, translucent

    // The car's quad is flat: a texel of its sprite is at the same place on the screen and in the world, linear in
    // (u, v) from its corners (SetTileVertUVs). Each drop covers one of the car's texels.
    const Vert* pV = gSpriteVerts;
    const f32 du = 1.0f / (pV[1].u - pV[0].u);
    const f32 dv = 1.0f / (pV[3].v - pV[0].v);
    // A texture at a time, the pool's then the splat's: the renderer draws a run of quads of one texture at once.
    for (s32 n = 0; n < 2 * pB->mNumDrops; n++)
    {
        const Drop& d = pB->mDrops[n % pB->mNumDrops];
        const s32 k = d.mRed;
        if (cu[k] < 0.0f || (kReds[k].mSprite < 0) != (n < pB->mNumDrops))
        {
            continue;
        }
        Vert verts[8];
        for (s32 i = 0; i < 4; i++)
        {
            const f32 tu = (d.mX + (i == 1 || i == 2) - pV[0].u) * du;
            const f32 tv = (d.mY + (i >= 2) - pV[0].v) * dv;
            for (s32 j = 0; j < 8; j += 4)
            {
                Vert& out = verts[j + i];
                out = pV[j + i];
                out.x = pV[j].x + tu * (pV[j + 1].x - pV[j].x) + tv * (pV[j + 3].x - pV[j].x);
                out.y = pV[j].y + tu * (pV[j + 1].y - pV[j].y) + tv * (pV[j + 3].y - pV[j].y);
                out.z = pV[j].z + tu * (pV[j + 1].z - pV[j].z) + tv * (pV[j + 3].z - pV[j].z);
            }
            verts[i].u = cu[k];
            verts[i].v = cv[k];
            verts[i].diff = kAlpha << 24 | 0xC0C0C0u;
        }
        pgbh_DrawQuad(flags, pTextures[k], verts, 255);
    }
}

void Reset()
{
    memset(sCars, 0, sizeof(sCars));
    memset(sPools, 0, sizeof(sPools));
    memset(sMarks, 0, sizeof(sMarks));
    memset(sTyres, 0, sizeof(sTyres));
    memset(sStains, 0, sizeof(sStains));
    memset(sPrints, 0, sizeof(sPrints));
    memset(sWalkers, 0, sizeof(sWalkers));
    sNextPool = sNextMark = sNextStain = sNextPrint = 0;
    sLayersUsed = 0;
}
} // namespace PortBloodEffects

