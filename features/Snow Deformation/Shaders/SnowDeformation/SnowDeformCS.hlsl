// =============================================================================
// SnowDeformCS — the persistent snow deformation mask, settled from GrassCollision's
// actor-contact heightfield. One thread per grid cell (8x8 groups, 64x64 dispatch for
// 512x512). This is the single mask the goal calls for: it tracks where collisions have
// been, so the snow keeps trails and footprints.
//
// Per texel:
//   1. WRAP-RESET: if the texel just scrolled onto a NEW world cell (camera moved), drop
//      the previous value so old dents don't smear onto fresh ground.
//   2. Read the current GrassCollision contact (absolute world Z).
//   3. PERSIST: keep the deepest (lowest) recent contact; refill upward over time so old
//      footprints slowly fill back in.
//
// Field semantics: ABSOLUTE world contact Z (R32_FLOAT). Untouched = NO_CONTACT (far above
// any surface => zero dent). Camera-centered toroidal grid identical to GrassCollision, so
// texel tc here == GrassCollision texel tc; the domain shader turns stored Z into a dent
// against the snow mesh's baked surface (penetration depth = intensity).
//
// Bindings (SnowDeformation::DeformationPass):
//   t3  = PrevDeformTex     (previous frame's mask, R32_FLOAT)
//   t5  = GrassCollisionTex (R16G16B16A16_UNORM, packed [0,1])
//   u0  = CurrDeformTex     (R32_FLOAT)
//   b5/b6/b12 = SharedData / FeatureData (snowDeformationSettings) / FrameBuffer
// =============================================================================

#include "Common/SharedData.hlsli"

Texture2D<float>  PrevDeformTex     : register(t3);
Texture2D<float4> GrassCollisionTex : register(t5);
RWTexture2D<float> CurrDeformTex     : register(u0);

static const uint  GRID_DIM_CS = 512;
static const float ZRANGE_X    = 2048.0;    // GrassCollision pack range (camera-relative): no contact
static const float ZRANGE_Y    = -2048.0;   // ... ground/contact
static const float NO_CONTACT  = 1.0e6;     // absolute Z far above any surface => zero dent

[numthreads(8, 8, 1)]
void main(uint3 DTid : SV_DispatchThreadID)
{
	uint2 tc = DTid.xy;
	if (any(tc >= GRID_DIM_CS))
		return;

	SharedData::SnowDeformationSettings s = SharedData::snowDeformationSettings;

	// ---- 1. Wrap-reset newly-exposed texels (camera scrolled this many cells) ----
	int marginX = (int)s.ValidMarginX;
	int marginY = (int)s.ValidMarginY;
	int dim     = (int)GRID_DIM_CS;
	int localX  = ((int)tc.x - (s.ArrayOriginX % dim) + dim) % dim;
	int localY  = ((int)tc.y - (s.ArrayOriginY % dim) + dim) % dim;
	bool isNew = false;
	if (marginX < 0 && localX >= dim + marginX) isNew = true;  // moved +X: new band at high localX
	if (marginX > 0 && localX <  marginX)       isNew = true;  // moved -X: new band at low localX
	if (marginY < 0 && localY >= dim + marginY) isNew = true;
	if (marginY > 0 && localY <  marginY)       isNew = true;

	float prev = isNew ? NO_CONTACT : PrevDeformTex[tc];

	// ---- 2. Current contact (absolute world Z) ----
	float fresh = NO_CONTACT;
	float packed = GrassCollisionTex[tc].x;
	if (packed > 0.01) {
		float camRelZ = lerp(ZRANGE_X, ZRANGE_Y, packed);
		fresh = camRelZ + FrameBuffer::CameraPosAdjust[0].z;
	}

	// ---- 3. Persist: deepest recent contact, refilling upward over time ----
	float refilled = min(NO_CONTACT, prev + s.SettlingRate * s.DeltaTime * max(s.SnowLayerDepth, 1.0));
	CurrDeformTex[tc] = min(fresh, refilled);
}
