#pragma once

// Compute shaders that write swayed positions into this plugin's copies of vertex buffers. The wind
// maths is Windswept's (K747, GPL-3), moved out of the vertex shader so no game or ENB shader has to
// be replaced.

namespace Shader
{
	// Shared wind field (Windswept). Prepended to both shaders.
	inline constexpr const char kWind[] = R"HLSL(
float2 BosLodWindOffset(float2 xy, float phase, float wind, float angle, float amplitude)
{
    float  p      = dot(xy, float2(0.00047, 0.00061)) + dot(xy, float2(0.0013, -0.0011));
    float  gust   = sin(phase * 1.10 + p) + 0.35 * sin(phase * 2.70 + p * 1.7);
    float  side   = 0.30 * sin(phase * 1.90 + p * 1.3);
    float2 dir    = float2(sin(angle), cos(angle));
    float2 perp   = float2(-dir.y, dir.x);
    float  strength = amplitude * (0.35 + 0.65 * saturate(wind));
    return (dir * (0.5 + 0.5 * gust) + perp * side) * strength;
}

float BosLodWindGust(float2 xy, float phase, float rnd, float strength, float rarity)
{
    float pulse = pow(saturate(sin(phase * 0.23 + rnd * 37.0 + dot(xy, float2(0.00031, 0.00027)))), max(rarity, 1.0));
    return 1.0 + strength * pulse;
}
)HLSL";

	// Distant billboard trees (object LOD). Per-vertex data comes from the CPU analysis.
	// Must match LodCB in Sway.cpp.
	inline constexpr const char kLod[] = R"HLSL(
cbuffer LodCB : register(b0)
{
    float4 gRow0;   // world = (R*s | t), row-major
    float4 gRow1;
    float4 gRow2;
    float4 gInv0;   // (R*s)^-1, xyz
    float4 gInv1;
    float4 gInv2;
    float4 gCam;    // camera position, world
    float4 gWindA;  // phase, wind, angle, amplitude
    float4 gWindB;  // bendExponent, treeSpread, flutter, flutterShare
    float4 gWindC;  // flutterSpeed, gustStrength, gustRarity, -
    float4 gWindD;  // minDistance, nearScale, nearRampEnd, -
    float4 gWindE;  // billboard sway, billboard shake, 3D canopy sway, 3D canopy wobble
    uint4  gInfo;   // movers, stride, fullPrecision, colourOffset | debug << 31 (0 = no tint)
};

struct Mover
{
    uint   vid;
    float3 pos;      // rest position, local
    uint   weights;  // bend (low 16 bits), radial (high 16 bits), unorm16
    uint   tree;     // index into gTrees
};

struct Tree
{
    float3 anchor;   // foot of the tree, local
    float  rnd;      // its own wind phase, 0..1
    float  scale;    // sway scale from its height
    float3 pad;
};

StructuredBuffer<Mover> gMovers : register(t0);
StructuredBuffer<Tree>  gTrees  : register(t1);
RWByteAddressBuffer     gVB     : register(u0);

// writes into gVB (declared by each shader before this point)
void StorePosition(uint addr, float3 p, uint fullPrecision)
{
    if (fullPrecision != 0) {
        gVB.Store3(addr, asuint(p));
    } else {
        uint w0 = f32tof16(p.x) | (f32tof16(p.y) << 16);
        uint w1 = (gVB.Load(addr + 4) & 0xFFFF0000) | f32tof16(p.z);  // keep the packed bitangent half
        gVB.Store2(addr, uint2(w0, w1));
    }
}

float3 ToWorld(float3 p)
{
    return float3(dot(gRow0.xyz, p) + gRow0.w, dot(gRow1.xyz, p) + gRow1.w, dot(gRow2.xyz, p) + gRow2.w);
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gInfo.x)
        return;

    Mover  m     = gMovers[id.x];
    Tree   tr    = gTrees[m.tree];
    float3 foot  = ToWorld(tr.anchor);
    // Fade by the tree's foot, not the vertex, so every piece of one tree gets the same amount.
    float  nearF = lerp(gWindD.y, 1.0, saturate((distance(foot, gCam.xyz) - gWindD.x) / max(gWindD.z - gWindD.x, 1.0)));
    float4 d     = float4(float(m.weights & 0xFFFF) / 65535.0, tr.rnd, tr.scale, float(m.weights >> 16) / 65535.0);  // bend, random, scale, radial
    float  phase = gWindA.x;

    float  bend  = pow(saturate(d.x), max(gWindB.x, 0.05));
    float  scale = bend * d.z * nearF;
    float2 kind  = ((m.weights >> 16) & 1) != 0 ? gWindE.xy : gWindE.zw;  // billboard card or 3D piece: sway, flutter

    // The whole tree samples the wind at its foot, so crossed cards lean together.
    float2 o = BosLodWindOffset(foot.xy, phase + d.y * gWindB.y, gWindA.y, gWindA.z, gWindA.w) * scale * kind.x;
    o *= BosLodWindGust(foot.xy, phase, d.y, gWindC.y, gWindC.z);

    float h  = frac((float)m.vid * 0.61803399) * 6.2831853;
    float fl = (frac(d.y * 7.31) < gWindB.w) ? sin(phase * gWindC.x + h) * gWindA.w * gWindB.z * kind.y * saturate(d.w) * scale : 0.0;
    o += float2(sin(h), cos(h)) * fl;

    float3 lo = float3(dot(gInv0.xyz, float3(o, 0.0)), dot(gInv1.xyz, float3(o, 0.0)), dot(gInv2.xyz, float3(o, 0.0)));
    StorePosition(m.vid * gInfo.y, m.pos + lo, gInfo.z);

    if (gInfo.w != 0) {  // debug: paint swaying vertices red (RGBA bytes, alpha kept)
        uint a = m.vid * gInfo.y + (gInfo.w & 0x7FFFFFFF);
        gVB.Store(a, (gVB.Load(a) & 0xFF000000) | 0x002828FF);
    }
}
)HLSL";

	// Nearby trees, any mesh. Every vertex bends by its height above the tree's base, measured in
	// the tree's own model space, so trunk, branches and leaves of one tree stay attached.
	// Must match NearCB in Sway.cpp.
	inline constexpr const char kNear[] = R"HLSL(
cbuffer NearCB : register(b0)
{
    float4 gTree0;  // shape local -> tree model space, row-major 3x4
    float4 gTree1;
    float4 gTree2;
    float4 gInv0;   // world direction -> shape local direction, xyz
    float4 gInv1;
    float4 gInv2;
    float4 gBase;   // tree foot in world xyz, w = tree random
    float4 gTreeA;  // zmin, height (tree space), bendExponent, amplitude at the top (world units)
    float4 gWindA;  // phase, wind, angle, treeSpread
    float4 gWindB;  // gustStrength, gustRarity, -, -
    float4 gTreeB;  // trunk stiffness (share of height that stays still), crown flex, tree->world scale, crown flex speed
    uint4  gInfo;   // vertices, stride, fullPrecision, colourOffset (0 = none) | debug << 31
};

ByteAddressBuffer   gRest : register(t0);
RWByteAddressBuffer gVB   : register(u0);

// writes into gVB (declared by each shader before this point)
void StorePosition(uint addr, float3 p, uint fullPrecision)
{
    if (fullPrecision != 0) {
        gVB.Store3(addr, asuint(p));
    } else {
        uint w0 = f32tof16(p.x) | (f32tof16(p.y) << 16);
        uint w1 = (gVB.Load(addr + 4) & 0xFFFF0000) | f32tof16(p.z);  // keep the packed bitangent half
        gVB.Store2(addr, uint2(w0, w1));
    }
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gInfo.x)
        return;

    uint   addr = id.x * gInfo.y;
    float3 p;
    if (gInfo.z != 0) {
        p = asfloat(gRest.Load3(addr));
    } else {
        uint2 w = gRest.Load2(addr);
        p = float3(f16tof32(w.x), f16tof32(w.x >> 16), f16tof32(w.y));
    }

    float3 t     = float3(dot(gTree0.xyz, p) + gTree0.w, dot(gTree1.xyz, p) + gTree1.w, dot(gTree2.xyz, p) + gTree2.w);
    float  phase = gWindA.x;

    // Like a real trunk: the lower part (gTreeB.x of the height) doesn't move at all, and the bend
    // grows smoothly above it. With an exponent above 1 the curve leaves the still trunk with no kink.
    float  stiff = saturate(gTreeB.x);
    float  zFlex = gTreeA.x + stiff * gTreeA.y;  // where the bend starts, tree space
    float  s     = saturate((t.z - zFlex) / max((1.0 - stiff) * gTreeA.y, 1.0));
    float  bend  = pow(s, max(gTreeA.z, 0.05));
    float  gust  = BosLodWindGust(gBase.xy, phase, gBase.w, gWindB.x, gWindB.y);
    float2 o     = BosLodWindOffset(gBase.xy, phase + gBase.w * gWindA.w, gWindA.y, gWindA.z, gTreeA.w) * bend * gust;

    // Crown flex: the outer branches swing a little on their own, a bit faster than the trunk, and
    // only in the bending part. It is a smooth function of the rest position, so nothing tears.
    float  r     = saturate(length(t.xy) / max(0.35 * gTreeA.y, 1.0));
    float  sp    = dot(t.xy, float2(0.0041, 0.0033)) + t.z * 0.0027 + gBase.w * 6.2831853;
    float  fs    = phase * gTreeB.w;
    float2 dir   = float2(sin(gWindA.z), cos(gWindA.z));
    float2 perp  = float2(-dir.y, dir.x);
    float  flexA = gTreeA.w * gTreeB.y * (0.35 + 0.65 * saturate(gWindA.y)) * sqrt(gust) * s * (0.3 + 0.7 * r);
    o += (dir * sin(fs + sp) + perp * 0.6 * sin(fs * 1.37 + sp * 1.9 + 1.3)) * flexA;

    // Bending doesn't stretch the tree: the swaying part dips a little as it moves sideways.
    float  above = max((t.z - zFlex) * gTreeB.z, 0.0);  // world units above the start of the bend
    float  dz    = -0.4 * dot(o, o) / max(above, 50.0);  // ~ arc-length keeping for a curved beam

    float3 w  = float3(o, dz);
    float3 lo = float3(dot(gInv0.xyz, w), dot(gInv1.xyz, w), dot(gInv2.xyz, w));
    StorePosition(addr, p + lo, gInfo.z);

    // The copy already holds the mesh's colours; only the debug tint writes them.
    uint colourOffset = gInfo.w & 0x7FFFFFFF;
    if ((gInfo.w >> 31) != 0 && colourOffset != 0) {
        uint c = gRest.Load(addr + colourOffset);
        gVB.Store(addr + colourOffset, (c & 0xFF000000) | 0x002828FF);  // red (RGBA bytes, alpha kept)
    }
}
)HLSL";
}
