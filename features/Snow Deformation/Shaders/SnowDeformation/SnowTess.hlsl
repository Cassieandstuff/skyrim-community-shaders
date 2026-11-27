// =============================================================================
// SnowTess.hlsl — hardware tessellation injected into the engine's Lighting draw
// of the procedural snow mesh.
//
//     VS (engine Lighting) -> HS (this) -> tessellator -> DS (this) -> PS (engine Lighting)
//
// HS/DS in/out mirror the Lighting VS_OUTPUT for the snow permutation (plain PBR object;
// see package/Shaders/Lighting.hlsl L72-111). WorldPosition is ABSOLUTE world space (CS
// forces world-space rendering), so the DS can sample the deform field by world XY and
// reproject with CameraViewProj[0].
//
// Deformation (the goal):
//  * HS tessellates WHERE the persistent mask shows a collision dent (adaptive, crack-free
//    via shared corner+midpoint sampling) — dense geometry only appears at footprints/trails.
//  * DS displaces by the dent = how far the collision sank into the snow (intensity),
//    window-gated to the camera-centered field. PreviousWorldPosition is displaced too so
//    motion vectors stay correct (static snow -> zero motion -> no TAA/FG streaks).
//  * DebugForceDeform = a hard +64u lift (no field) — an unmistakable on/off pipeline test,
//    independent of the field and the WorldPosition-space assumption.
// =============================================================================

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"

// Deform field (absolute contact Z) + WRAP linear sampler, bound on the DS by the detour.
Texture2D<float> TexSnowDeform : register(t0);
SamplerState     DeformSampler : register(s0);

struct SnowVSOut
{
	float4 Position             : SV_POSITION0;
	float2 TexCoord0           : TEXCOORD0;
	float3 TBN0                : TEXCOORD1;
	float3 TBN1                : TEXCOORD2;
	float3 TBN2                : TEXCOORD3;
	float4 WorldPosition       : POSITION1;
	float4 PreviousWorldPosition : POSITION2;
	float4 Color               : COLOR0;
	float4 FogParam            : COLOR1;
	float3 ModelPosition       : TEXCOORD12;
};

struct SnowPatchConstant
{
	float Edges[3]  : SV_TessFactor;
	float Inside[1] : SV_InsideTessFactor;
};

// Dent depth at an absolute world XY against the baked surface Z. Window-gated: positions
// outside the camera-centered field window return 0 (no aliasing of tiled WRAP data).
float SnowDentAt(float2 worldXY, float surfaceZ, float layerDepth)
{
	SharedData::SnowDeformationSettings s = SharedData::snowDeformationSettings;
	float2 baseUV = (worldXY - float2(s.PosOffsetX, s.PosOffsetY)) / 4096.0 + 0.5;
	if (any(baseUV < 0.0) || any(baseUV > 1.0))
		return 0.0;  // outside the deform window
	float2 uv = baseUV + float2((float)s.ArrayOriginX, (float)s.ArrayOriginY) / 512.0;
	float contactZ = TexSnowDeform.SampleLevel(DeformSampler, uv, 0);  // absolute Z; untouched = NO_CONTACT
	return clamp(surfaceZ - contactZ, 0.0, layerDepth);
}

// =============================================================================
// Hull shader: uniform tessellation within a view-depth radius (crack-free).
// =============================================================================
#ifdef HULLSHADER

float DentFactor(float dent, float gain, float maxFactor)
{
	return 1.0 + saturate(dent * gain) * (maxFactor - 1.0);
}

SnowPatchConstant PatchConstant(InputPatch<SnowVSOut, 3> patch, uint pid : SV_PrimitiveID)
{
	SnowPatchConstant o;
	SharedData::SnowDeformationSettings s = SharedData::snowDeformationSettings;
	float maxFactor = clamp(s.TessellationScale * 64.0, 1.0, 64.0);
	float gain      = 1.0 / max(s.SnowLayerDepth, 1.0);

	// Collision-driven (goal #1): tessellate where the mask shows a dent. Sample the dent at
	// the 3 corners, the 3 edge midpoints, and the centre. Edge factor = max over its two
	// corners + shared midpoint, so adjacent patches agree on the shared edge (crack-free)
	// AND a contact crossing the edge is caught; the centre tap catches contacts inside a
	// patch. SnowDentAt window-gates, so patches outside the deform window skip all samples
	// and stay at factor 1.
	float3 p0 = patch[0].WorldPosition.xyz, p1 = patch[1].WorldPosition.xyz, p2 = patch[2].WorldPosition.xyz;
	float d0 = SnowDentAt(p0.xy, p0.z, s.SnowLayerDepth);
	float d1 = SnowDentAt(p1.xy, p1.z, s.SnowLayerDepth);
	float d2 = SnowDentAt(p2.xy, p2.z, s.SnowLayerDepth);
	float3 m12 = 0.5 * (p1 + p2), m20 = 0.5 * (p2 + p0), m01 = 0.5 * (p0 + p1);
	float dm12 = SnowDentAt(m12.xy, m12.z, s.SnowLayerDepth);
	float dm20 = SnowDentAt(m20.xy, m20.z, s.SnowLayerDepth);
	float dm01 = SnowDentAt(m01.xy, m01.z, s.SnowLayerDepth);
	float3 cc = (p0 + p1 + p2) / 3.0;
	float  dc = SnowDentAt(cc.xy, cc.z, s.SnowLayerDepth);

	o.Edges[0]  = DentFactor(max(d1, max(dm12, d2)), gain, maxFactor);  // edge v1-v2 (opposite v0)
	o.Edges[1]  = DentFactor(max(d2, max(dm20, d0)), gain, maxFactor);  // edge v2-v0 (opposite v1)
	o.Edges[2]  = DentFactor(max(d0, max(dm01, d1)), gain, maxFactor);  // edge v0-v1 (opposite v2)
	float dMax  = max(dc, max(dm12, max(dm20, max(dm01, max(d0, max(d1, d2))))));
	o.Inside[0] = DentFactor(dMax, gain, maxFactor);
	return o;
}

[domain("tri")]
[partitioning("fractional_even")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(3)]
[patchconstantfunc("PatchConstant")]
[maxtessfactor(64.0)]
SnowVSOut main(InputPatch<SnowVSOut, 3> patch, uint i : SV_OutputControlPointID, uint pid : SV_PrimitiveID)
{
	return patch[i];
}

#endif  // HULLSHADER

// =============================================================================
// Domain shader: interpolate, displace (field or debug lift), reproject.
// =============================================================================
#ifdef DOMAINSHADER

[domain("tri")]
SnowVSOut main(SnowPatchConstant pc, float3 bary : SV_DomainLocation, const OutputPatch<SnowVSOut, 3> patch)
{
	SnowVSOut o;

	o.TexCoord0            = bary.x * patch[0].TexCoord0            + bary.y * patch[1].TexCoord0            + bary.z * patch[2].TexCoord0;
	o.TBN0                 = bary.x * patch[0].TBN0                 + bary.y * patch[1].TBN0                 + bary.z * patch[2].TBN0;
	o.TBN1                 = bary.x * patch[0].TBN1                 + bary.y * patch[1].TBN1                 + bary.z * patch[2].TBN1;
	o.TBN2                 = bary.x * patch[0].TBN2                 + bary.y * patch[1].TBN2                 + bary.z * patch[2].TBN2;
	o.WorldPosition        = bary.x * patch[0].WorldPosition        + bary.y * patch[1].WorldPosition        + bary.z * patch[2].WorldPosition;
	o.PreviousWorldPosition = bary.x * patch[0].PreviousWorldPosition + bary.y * patch[1].PreviousWorldPosition + bary.z * patch[2].PreviousWorldPosition;
	o.Color                = bary.x * patch[0].Color                + bary.y * patch[1].Color                + bary.z * patch[2].Color;
	o.FogParam             = bary.x * patch[0].FogParam             + bary.y * patch[1].FogParam             + bary.z * patch[2].FogParam;
	o.ModelPosition        = bary.x * patch[0].ModelPosition        + bary.y * patch[1].ModelPosition        + bary.z * patch[2].ModelPosition;

	SharedData::SnowDeformationSettings s = SharedData::snowDeformationSettings;

	if (s.DebugForceDeform != 0) {
		// Pipeline test: hard, unmistakable +64u lift (no field, no cbuffer-value dependence).
		o.WorldPosition.z         += 64.0;
		o.PreviousWorldPosition.z += 64.0;
	} else {
		float dent = SnowDentAt(o.WorldPosition.xy, o.WorldPosition.z, s.SnowLayerDepth);
		o.WorldPosition.z         -= dent;
		o.PreviousWorldPosition.z -= dent;  // keep motion vectors correct (static snow -> 0 motion)
	}

	o.Position = mul(FrameBuffer::CameraViewProj[0], float4(o.WorldPosition.xyz, 1.0));
	return o;
}

#endif  // DOMAINSHADER
