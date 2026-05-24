// =============================================================================
// SnowDeformCS — builds the snow contact field from GrassCollision's actor-contact
// heightfield. One thread per grid cell (8x8 groups, 64x64 dispatch for 512x512).
//
// DE-CONFOUND PASS: TRANSIENT. Each texel = the CURRENT-frame contact only (no
// accumulation / settling across frames). This removes the toroidal wrap-stale smear so
// we can confirm field + displacement + alignment in isolation. Persistence (accumulate
// the lowest recent contact + slow refill) returns next, together with a wrap-reset that
// clears texels scrolling onto new world cells.
//
// Field semantics: ABSOLUTE world contact Z (R32_FLOAT). Untouched texels = NO_CONTACT
// (far above any surface => zero dent). Camera-centered toroidal grid identical to
// GrassCollision, so texel tc here == GrassCollision texel tc.
//
// Bindings (SnowDeformation::DeformationPass):
//   t5  = GrassCollisionTex (R16G16B16A16_UNORM, packed [0,1])
//   u0  = CurrDeformTex     (R32_FLOAT)
//   b12 = FrameBuffer (CameraPosAdjust). (t3 PrevDeformTex bound but unused while transient.)
// =============================================================================

#include "Common/SharedData.hlsli"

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

	// Current contact (absolute world Z). packed.x ~0 => no contact (high); ->1 => ground.
	float contactZ = NO_CONTACT;
	float packed = GrassCollisionTex[tc].x;
	if (packed > 0.01) {
		float camRelZ = lerp(ZRANGE_X, ZRANGE_Y, packed);
		contactZ = camRelZ + FrameBuffer::CameraPosAdjust[0].z;
	}

	CurrDeformTex[tc] = contactZ;  // transient: no accumulation
}
