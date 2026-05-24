// Snow deformation grid math.
// Converts an ABSOLUTE world XY to the deform-field UV, replicating GrassCollision's
// camera-centered toroidal mapping EXACTLY (same PosOffset + ArrayOrigin, computed
// CPU-side from the same eyePos). Because the grids are identical, the deform CS reads
// GrassCollisionTex[tc] and writes our field[tc] 1:1, and this UV resolves to the same
// texel the CS wrote. Sample with a WRAP address-mode sampler.
//
// Requires SharedData.hlsli first (provides snowDeformationSettings).

#ifndef __SNOW_DEFORMATION_HLSLI__
#define __SNOW_DEFORMATION_HLSLI__

namespace SnowDeformGrid
{
	static const uint  GRID_DIM   = 512;
	static const float WORLD_SIZE = 4096.0;

	// worldXY (absolute) -> field UV. PosOffset = cellOrigin - eyePos (camera-space);
	// ArrayOrigin is the toroidal wrap. Matches GrassCollision::GetCollision: the WRAP
	// sampler applies the (cell + ArrayOrigin) % DIM toroidal fold, and the half-texel
	// centering falls out of hardware bilinear.
	float2 WorldToGridUV(float2 worldXY)
	{
		SharedData::SnowDeformationSettings s = SharedData::snowDeformationSettings;
		float2 uv = (worldXY - float2(s.PosOffsetX, s.PosOffsetY)) / WORLD_SIZE + 0.5;
		uv += float2((float)s.ArrayOriginX, (float)s.ArrayOriginY) / (float)GRID_DIM;
		return uv;
	}
}

#endif  // __SNOW_DEFORMATION_HLSLI__
