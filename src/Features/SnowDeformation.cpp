#include "Globals.h"
#include "SnowDeformation.h"

#include "GrassCollision.h"  // full type — Globals.h only forward-declares it (DeformationPass reads its map)

#include "TruePBR/BSLightingShaderMaterialPBR.h"

#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/bhkPickData.h"
#include "RE/B/bhkWorld.h"
#include "RE/N/NiNode.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/T/TES.h"
#include "RE/T/TESObjectCELL.h"
#include "Utils/Game.h"

#include "Hooks.h"
#include "State.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <array>
#include <cmath>

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	SnowDeformation::Settings,
	Enable,
	SnowLayerDepth,
	SnowCutMaxDelta,
	SnowGroundEps,
	TessellationScale,
	TessellationFalloff,
	SettlingRate,
	DebugRipple)

bool SnowDeformation::HasShaderDefine(RE::BSShader::Type)
{
	return false;
}

// =============================================================================
// Mesh constants + helpers (engine-native land-vertex format).  Ported verbatim
// from the pre-untangle implementation (now in src/Features/_SnowArchive/) — the
// 33×33 grid, vertex layout, and index buffer were all verified sound.
// =============================================================================
namespace
{
	// Deform field grid (camera-centered toroidal): 512² @ 8 units/texel = 4096-unit
	// window. Matches GrassCollision's grid (cellID = round(eyePos/8)) so our texel tc
	// reads its texel tc directly. NO_CONTACT = an absolute Z far above any surface, so
	// untouched texels resolve to zero dent (and is the clear value).
	constexpr int     GRID_DIM        = 512;
	constexpr float   GRID_CELL_SIZE  = 8.0f;
	constexpr float   GRID_WORLD_SIZE = 4096.0f;
	constexpr float   kNoContactZ     = 1.0e6f;

	// 33×33 verts / 32×32 quads → 64 units/vert across a 2048-unit cell-quad.
	constexpr int     LAND_VERTS_PER_SIDE = 33;
	constexpr int     LAND_QUADS_PER_SIDE = 32;
	constexpr int     LAND_VERTS          = LAND_VERTS_PER_SIDE * LAND_VERTS_PER_SIDE;        // 1089
	constexpr int     LAND_INDICES        = LAND_QUADS_PER_SIDE * LAND_QUADS_PER_SIDE * 6;    // 6144
	constexpr uint8_t LAND_VERTEX_STRIDE  = 32;
	constexpr float   LAND_QUAD_SIZE      = 2048.0f;
	constexpr float   LAND_VERT_SPACING   = LAND_QUAD_SIZE / LAND_QUADS_PER_SIDE;             // 64
	constexpr float   CELL_SIZE           = 4096.0f;                                          // 2×2 quads

	// Texture-tiling factor (material texCoordScale): UVs span [0,1] over the quad,
	// so without repeats the texture stretches to ~2 units/texel.  8 reads clean.
	constexpr float kSnowUVTileRepeats = 8.0f;

	// No-snow sentinel Z: vertices set to this collapse their triangles into
	// far-below degenerates the GPU discards (water / steep / no-data texels).
	constexpr float DEAD_Z = -1.0e6f;

	// Slope cutoff: reject faces steeper than ~70° (raycast normal up-component).
	constexpr float kSlopeCosThreshold = 0.342f;

	// VertexDesc bit layout (32-byte: pos/uv/normal/tangent/color; VF_TANGENT is
	// REQUIRED for the PBR lighting path's BINORMAL0 binding).
	constexpr uint64_t kSnowVertexDesc =
		uint64_t{ 8 } |
		(uint64_t{ 0 } << 4) |
		(uint64_t{ 4 } << 8) |
		(uint64_t{ 5 } << 16) |
		(uint64_t{ 6 } << 20) |
		(uint64_t{ 7 } << 24) |
		(uint64_t{ 0x3B } << 44);

	consteval uint32_t DecodeAttributeOffset(uint64_t desc, uint32_t attr)
	{
		return (desc >> (4 * attr + 2)) & 0x3C;
	}
	consteval uint32_t DecodeVertexSize(uint64_t desc)
	{
		return (desc << 2) & 0x3C;
	}
	static_assert(DecodeVertexSize(kSnowVertexDesc) == LAND_VERTEX_STRIDE);
	static_assert(DecodeAttributeOffset(kSnowVertexDesc, 0) == 0);
	static_assert(DecodeAttributeOffset(kSnowVertexDesc, 1) == 16);
	static_assert(DecodeAttributeOffset(kSnowVertexDesc, 3) == 20);
	static_assert(DecodeAttributeOffset(kSnowVertexDesc, 4) == 24);
	static_assert(DecodeAttributeOffset(kSnowVertexDesc, 5) == 28);
	static_assert(((kSnowVertexDesc >> 44) & 0xFFFF) == 0x3B);

	// The index buffer is built per-mesh in BuildSnowQuadMesh — the alternating-
	// diagonal triangulation with a per-triangle height-spread CUT (omitting
	// triangles that bridge a sharp discontinuity or a DEAD_Z no-snow vertex).

	// Pack one 32-byte vertex.  pos float4 @0, uv i16-unorm @16, normal i16-snorm
	// @20, tangent i16-snorm @24, color RGBA8 @28.
	inline void PackSnowVertex(uint8_t* dst,
		float x, float y, float z,
		float nx, float ny, float /*nz*/,
		float u, float v,
		uint8_t color)
	{
		const float pos[4] = { x, y, z, 1.0f };
		std::memcpy(dst + 0, pos, sizeof(pos));

		const auto to_i16_unorm = [](float t) -> int16_t {
			const float c = std::clamp(t, 0.0f, 1.0f) * 32767.0f;
			return static_cast<int16_t>(c + (c >= 0.0f ? 0.5f : -0.5f));
		};
		const int16_t uv[2] = { to_i16_unorm(u), to_i16_unorm(v) };
		std::memcpy(dst + 16, uv, sizeof(uv));

		const auto to_i16_snorm = [](float t) -> int16_t {
			const float c = std::clamp(t, -1.0f, 1.0f) * 32767.0f;
			return static_cast<int16_t>(c + (c >= 0.0f ? 0.5f : -0.5f));
		};
		const int16_t normal[2] = { to_i16_snorm(nx), to_i16_snorm(ny) };
		std::memcpy(dst + 20, normal, sizeof(normal));

		// Flat horizontal grid → tangent (1,0,0); shader recovers a well-formed TBN
		// from the normal map.  (VF_TANGENT slot — required by the PBR VS.)
		const int16_t tangent[2] = { to_i16_snorm(1.0f), to_i16_snorm(0.0f) };
		std::memcpy(dst + 24, tangent, sizeof(tangent));

		dst[28] = color;
		dst[29] = color;
		dst[30] = color;
		dst[31] = 0xFFu;
	}

	// Fill a LAND_VERTS-count VB buffer.  a_heights are ABSOLUTE world Z per vertex
	// (the raycast-draped surface, or DEAD_Z for no-snow).  Vertex XY is local to
	// the quad (0..2048); the wrapper + mesh transform place the quad in the world,
	// and vertex Z carries the absolute draped height directly.
	void PackSnowVertices(uint8_t* a_dst, const float* a_heights)
	{
		for (int row = 0; row < LAND_VERTS_PER_SIDE; ++row) {
			for (int col = 0; col < LAND_VERTS_PER_SIDE; ++col) {
				const int idx = row * LAND_VERTS_PER_SIDE + col;
				PackSnowVertex(a_dst + idx * LAND_VERTEX_STRIDE,
					col * LAND_VERT_SPACING,
					row * LAND_VERT_SPACING,
					a_heights[idx],
					0.0f, 0.0f, 1.0f,
					static_cast<float>(col) / LAND_QUADS_PER_SIDE,
					static_cast<float>(row) / LAND_QUADS_PER_SIDE,
					0xFFu);
			}
		}
	}

	// Collision layers snow may sit on.  Any other topmost hit (player/NPC capsule,
	// clutter, trees, water...) is handled by the caller: water → no snow, the rest
	// → GetLandHeight fallback.
	bool IsSnowSurfaceLayer(RE::COL_LAYER a_layer) noexcept
	{
		switch (a_layer) {
		case RE::COL_LAYER::kStatic:
		case RE::COL_LAYER::kAnimStatic:
		case RE::COL_LAYER::kTerrain:
		case RE::COL_LAYER::kGround:
			return true;
		default:
			return false;
		}
	}
}

// =============================================================================
// Engine texture loading (BSShaderManager::GetTexture).  AE-only.
// =============================================================================
RE::NiPointer<RE::NiSourceTexture> SnowDeformation::LoadEngineTexture(const char* a_dataRelativePath)
{
	if (!REL::Module::IsAE())
		return nullptr;
	if (!a_dataRelativePath || !*a_dataRelativePath)
		return nullptr;

	char      fullPath[260];
	const int written = std::snprintf(fullPath, sizeof(fullPath), "Data\\%s", a_dataRelativePath);
	if (written < 0 || written >= static_cast<int>(sizeof(fullPath))) {
		logger::warn("[SnowDeformation] LoadEngineTexture: path too long: {}", a_dataRelativePath);
		return nullptr;
	}

	using BSShaderManager_GetTexture_t =
		void (*)(const char*, bool, RE::NiPointer<RE::NiTexture>*, bool);
	static const REL::Relocation<BSShaderManager_GetTexture_t>
		GetTexture{ REL::Offset(0x1480030) };

	RE::NiPointer<RE::NiTexture> result;
	GetTexture(fullPath, /*useFullLoader=*/true, &result, /*useErrFallback=*/false);
	if (!result)
		return nullptr;

	return RE::NiPointer<RE::NiSourceTexture>(
		static_cast<RE::NiSourceTexture*>(result.get()));
}

void SnowDeformation::EnsureSnowTexturesLoaded()
{
	if (snowDiffuseTexture && snowNormalTexture && snowRmaosTexture)
		return;

	if (!snowDiffuseTexture)
		snowDiffuseTexture = LoadEngineTexture("Textures\\PBR\\landscape\\snow01.dds");
	if (!snowNormalTexture)
		snowNormalTexture = LoadEngineTexture("Textures\\PBR\\landscape\\snow01_n.dds");
	if (!snowRmaosTexture)
		snowRmaosTexture = LoadEngineTexture("Textures\\PBR\\landscape\\snow01_rmaos.dds");

	const auto& stateData = globals::game::graphicsState->GetRuntimeData();
	const auto* defNormal = stateData.defaultTextureNormalMap.get();
	const auto* defWhite  = stateData.defaultTextureWhite.get();
	const auto* defBlack  = stateData.defaultTextureBlack.get();

	auto classify = [&](const RE::NiPointer<RE::NiSourceTexture>& tex) -> const char* {
		if (!tex)                   return "NULL";
		if (tex.get() == defNormal) return "DEFAULT_NORMAL (file not found)";
		if (tex.get() == defWhite)  return "DEFAULT_WHITE  (file not found)";
		if (tex.get() == defBlack)  return "DEFAULT_BLACK  (file not found)";
		return "OK (loaded)";
	};

	logger::info("[SnowDeformation] snow PBR textures: diffuse={} normal={} rmaos={}",
		classify(snowDiffuseTexture), classify(snowNormalTexture), classify(snowRmaosTexture));
}

// =============================================================================
// BuildSnowQuadMesh — one 33×33 PBR snow grid for a cell-quad, draped to the
// per-vertex world Z in a_heights.  Engine factory plumbing ported verbatim from
// the archive (Renderer::CreateTriShape + BSTriShape::Create + the PBR property/
// material setup).  AE-only.  Returns ready for AttachChild.
// =============================================================================
RE::NiPointer<RE::BSTriShape> SnowDeformation::BuildSnowQuadMesh(const float* a_heights)
{
	if (!REL::Module::IsAE())
		return nullptr;

	auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
	auto* memmgr   = RE::MemoryManager::GetSingleton();
	if (!renderer || !memmgr)
		return nullptr;

	EnsureSnowTexturesLoaded();
	if (!snowDiffuseTexture || !snowNormalTexture)
		return nullptr;

	// ---- 1) Pack the vertex stream (draped Z baked in). ----
	constexpr size_t kVertexBytes = static_cast<size_t>(LAND_VERTS) * LAND_VERTEX_STRIDE;
	std::array<uint8_t, kVertexBytes> vbuf{};
	PackSnowVertices(vbuf.data(), a_heights);

	// ---- 1b) Build the CUT index buffer from the heights.  Emit each triangle
	//          only when its 3 vertices' Z-spread is within SnowCutMaxDelta;
	//          triangles bridging a discontinuity (roof edge, trunk) or touching a
	//          DEAD_Z no-snow vertex have a huge spread → omitted.  This removes the
	//          vertical skirts/spikes and subsumes the old DEAD_Z-degenerate hack.
	std::array<uint16_t, LAND_INDICES> ib;
	uint32_t                           ic     = 0;
	const float                        cutMax = settings.SnowCutMaxDelta;
	auto tryEmit = [&](uint16_t a, uint16_t b, uint16_t c) {
		const float za   = a_heights[a], zb = a_heights[b], zc = a_heights[c];
		const float zmin = std::min({ za, zb, zc });
		const float zmax = std::max({ za, zb, zc });
		if (zmax - zmin <= cutMax) {
			ib[ic++] = a;
			ib[ic++] = b;
			ib[ic++] = c;
		}
	};
	for (int row = 0; row < LAND_QUADS_PER_SIDE; ++row) {
		for (int col = 0; col < LAND_QUADS_PER_SIDE; ++col) {
			const uint16_t BL = static_cast<uint16_t>(row * LAND_VERTS_PER_SIDE + col);
			const uint16_t BR = static_cast<uint16_t>(BL + 1);
			const uint16_t TL = static_cast<uint16_t>(BL + LAND_VERTS_PER_SIDE);
			const uint16_t TR = static_cast<uint16_t>(TL + 1);
			if (((col + row) & 1) == 0) {
				tryEmit(TR, TL, BL);
				tryEmit(BL, BR, TR);
			} else {
				tryEmit(TL, BL, BR);
				tryEmit(BR, TR, TL);
			}
		}
	}
	if (ic == 0)
		return nullptr;  // every triangle cut — no snow mesh here

	// ---- 2) Renderer::CreateTriShape (engine factory; D3D11 VB+IB). ----
	using Renderer_CreateTriShape_t = RE::BSGraphics::TriShape* (*)(
		RE::BSGraphics::Renderer*, void*, uint32_t, uint64_t, void*, uint32_t);
	static const REL::Relocation<Renderer_CreateTriShape_t>
		Renderer_CreateTriShape{ REL::Offset(0xE45F70) };

	auto* rd = Renderer_CreateTriShape(
		renderer,
		vbuf.data(), static_cast<uint32_t>(kVertexBytes),
		kSnowVertexDesc,
		reinterpret_cast<void*>(ib.data()),
		ic);
	if (!rd)
		return nullptr;

	// ---- 3) BSTriShape::Create. ----
	using BSTriShape_Create_t = RE::BSTriShape* (*)();
	static const REL::Relocation<BSTriShape_Create_t>
		BSTriShape_Create{ REL::Offset(0xD2D730) };

	auto* tri = BSTriShape_Create();
	if (!tri) {
		logger::warn("[SnowDeformation] BSTriShape::Create returned null (leaking rd {})",
			static_cast<void*>(rd));
		return nullptr;
	}

	// ---- 4) Wire renderer data + counts. ----
	auto& geomData        = tri->GetGeometryRuntimeData();
	geomData.rendererData = rd;
	std::memcpy(&geomData.vertexDesc, &kSnowVertexDesc, sizeof(uint64_t));

	auto& triData         = tri->GetTrishapeRuntimeData();
	triData.vertexCount   = static_cast<uint16_t>(LAND_VERTS);
	triData.triangleCount = static_cast<uint16_t>(ic / 3);

	// ---- 5) Model bound from the ACTUAL draped vertices.
	//   CRITICAL: each vertex's LOCAL Z is the ABSOLUTE world Z (the draped height),
	//   and the mesh node sits at world z=0.  A fixed local-z=0 bound therefore sits
	//   at world z=0 — DECOUPLED from the geometry's real altitude — so the engine
	//   frustum/occlusion-culls against the wrong location (snow pops in/out as the
	//   z=0 proxy goes off-screen / behind occluders while the real snow doesn't, and
	//   geometry beyond the fixed radius is dropped entirely).  Bound to the real Z
	//   range so the world bound tracks the geometry.  (See the offset-worldbound
	//   investigation note in the Skyrim Precombines project.)
	float minZ = 1.0e30f, maxZ = -1.0e30f;
	for (int i = 0; i < LAND_VERTS; ++i) {
		const float z = a_heights[i];
		if (z <= DEAD_Z * 0.5f)  // skip no-snow (cut) vertices
			continue;
		minZ = std::min(minZ, z);
		maxZ = std::max(maxZ, z);
	}
	if (minZ > maxZ)  // no valid verts (shouldn't happen once ic>0) — safe default
		minZ = maxZ = 0.0f;

	const float half   = LAND_QUAD_SIZE * 0.5f;     // quad half-extent in X/Y (1024)
	const float diagXY = half * 1.41421356f;        // corner distance from the quad centre
	const float midZ   = 0.5f * (minZ + maxZ);
	const float halfZ  = 0.5f * (maxZ - minZ);

	auto& modelData = tri->GetModelData();
	modelData.modelBound.center = RE::NiPoint3{ half, half, midZ };
	modelData.modelBound.radius = diagXY + halfZ + 16.0f;  // sum (≥ hypotenuse) → safely covers all verts

	// ---- 6) BSLightingShaderProperty: allocate + in-place ctor. ----
	auto* prop = static_cast<RE::BSLightingShaderProperty*>(
		memmgr->Allocate(sizeof(RE::BSLightingShaderProperty), 0, false));
	if (!prop)
		return RE::NiPointer<RE::BSTriShape>(tri);

	using BSLightingShaderProperty_Ctor_t =
		RE::BSShaderProperty* (*)(RE::BSLightingShaderProperty*);
	static const REL::Relocation<BSLightingShaderProperty_Ctor_t>
		BSLightingShaderProperty_Ctor{ REL::Offset(0x14ACC20) };
	BSLightingShaderProperty_Ctor(prop);

	// ---- 7) PBR material (engine clones the stack-temp via SetMaterial). ----
	{
		BSLightingShaderMaterialPBR srcMaterial;
		prop->SetMaterial(&srcMaterial, true);
	}
	auto* pbrMat = static_cast<BSLightingShaderMaterialPBR*>(prop->material);

	pbrMat->diffuseTexture = snowDiffuseTexture;
	pbrMat->normalTexture  = snowNormalTexture;
	pbrMat->texCoordScale[0] = { kSnowUVTileRepeats, kSnowUVTileRepeats };
	pbrMat->texCoordScale[1] = { kSnowUVTileRepeats, kSnowUVTileRepeats };

	const auto& stateData = globals::game::graphicsState->GetRuntimeData();
	pbrMat->rmaosTexture        = snowRmaosTexture ? snowRmaosTexture : stateData.defaultTextureWhite;
	pbrMat->emissiveTexture     = stateData.defaultTextureBlack;
	pbrMat->displacementTexture = stateData.defaultTextureBlack;
	pbrMat->featuresTexture0    = stateData.defaultTextureWhite;
	pbrMat->featuresTexture1    = stateData.defaultTextureWhite;

	pbrMat->pbrFlags.set(PBRFlags::Subsurface);
	pbrMat->specularColorScale = 0.85f;
	pbrMat->specularPower      = 0.04f;

	{
		constexpr RE::NiColor whiteColor(1.f, 1.f, 1.f);
		if (prop->emissiveColor)
			*prop->emissiveColor = whiteColor;
		prop->emissiveMult = 0.f;
	}

	using F = RE::BSShaderProperty::EShaderPropertyFlag8;
	prop->SetFlags(F::kCastShadows, true);
	prop->SetFlags(F::kReceiveShadows, true);
	prop->SetFlags(F::kVertexLighting, true);  // PBR-path signal

	// ---- 8) Attach property. ----
	geomData.shaderProperty = RE::NiPointer<RE::BSShaderProperty>(prop);

	return RE::NiPointer<RE::BSTriShape>(tri);
}

// =============================================================================
// Havok surface raycast (height source) — convention pinned by the M-A.1 probes.
// =============================================================================
bool SnowDeformation::PickHavokRay(float a_worldX, float a_worldY,
	float& a_outZ, RE::NiPoint3& a_outNormal, RE::COL_LAYER& a_outLayer)
{
	auto* player = RE::PlayerCharacter::GetSingleton();
	if (!player)
		return false;
	auto* cell = player->GetParentCell();
	if (!cell)
		return false;
	auto* world = cell->GetbhkWorld();
	if (!world)
		return false;

	constexpr float kHigh = 1.0e5f;
	constexpr float kLen  = 2.0e5f;
	const float     s     = RE::bhkWorld::GetWorldScale();

	RE::bhkPickData pick{};
	pick.rayInput.from = RE::hkVector4(a_worldX * s, a_worldY * s, kHigh * s, 1.0f);
	pick.rayInput.to   = RE::hkVector4(a_worldX * s, a_worldY * s, (kHigh - kLen) * s, 1.0f);

	world->PickObject(pick);

	if (pick.rayOutput.rootCollidable == nullptr || pick.pickFailed)
		return false;

	a_outZ     = kHigh - kLen * pick.rayOutput.hitFraction;
	a_outLayer = pick.rayOutput.rootCollidable->GetCollisionLayer();

	alignas(16) float n[4];
	_mm_store_ps(n, pick.rayOutput.normal.quad);
	a_outNormal = { n[0], n[1], n[2] };
	return true;
}

// =============================================================================
// CaptureSurfaceProbe — debug button: on-demand labeled probe block in the log.
// =============================================================================
void SnowDeformation::CaptureSurfaceProbe(const char* a_label)
{
	const char* label = (a_label && *a_label) ? a_label : "(unlabeled)";
	logger::info("================ SURFACE PROBE: \"{}\" ================", label);

	auto* player = RE::PlayerCharacter::GetSingleton();
	if (!player) {
		logger::info("[probe] no player singleton");
		logger::info("=======================================================");
		return;
	}
	const RE::NiPoint3 ppos = player->GetPosition();

	float landH = -1.0e10f;
	if (auto* tes = RE::TES::GetSingleton())
		tes->GetLandHeight(ppos, landH);

	logger::info("[probe] player=({:.2f},{:.2f},{:.2f}) landH={:.2f}", ppos.x, ppos.y, ppos.z, landH);

	auto sample = [&](const char* a_tag, float a_wx, float a_wy) {
		float         rayZ  = 0.0f;
		RE::NiPoint3  nrm{};
		RE::COL_LAYER layer  = RE::COL_LAYER::kUnidentified;
		const bool    hit    = PickHavokRay(a_wx, a_wy, rayZ, nrm, layer);
		const bool    isSurf = hit && IsSnowSurfaceLayer(layer);

		float landZ = -1.0e10f;
		if (auto* tes = RE::TES::GetSingleton())
			tes->GetLandHeight(RE::NiPoint3{ a_wx, a_wy, 0.0f }, landZ);

		const float finalZ = isSurf ? rayZ : landZ;
		logger::info("[probe] {:<12} hit={} layer={}({}) surf={} rayZ={:.2f} landZ={:.2f} -> finalZ={:.2f} src={} nUp={:.3f} slopeOK={}",
			a_tag, hit, RE::CollisionLayerToString(layer), static_cast<int>(layer),
			isSurf, rayZ, landZ, finalZ, isSurf ? "raycast" : "LAND",
			nrm.z, nrm.z >= kSlopeCosThreshold);
	};

	sample("player XY",   ppos.x,          ppos.y);
	sample("offset +300", ppos.x + 300.0f, ppos.y + 300.0f);
	sample("offset -300", ppos.x - 300.0f, ppos.y - 300.0f);

	logger::info("=======================================================");
}

// =============================================================================
// Cell-anchored snow lifecycle (TESCellFullyLoadedEvent + BSFadeNode).
// =============================================================================
void SnowDeformation::RegisterCellSink()
{
	if (cellSinkRegistered)
		return;
	if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton()) {
		holder->AddEventSink<RE::TESCellFullyLoadedEvent>(this);
		cellSinkRegistered = true;
		logger::info("[SnowDeformation] TESCellFullyLoadedEvent sink registered");
	}
}

void SnowDeformation::UnregisterCellSink()
{
	if (!cellSinkRegistered)
		return;
	if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton())
		holder->RemoveEventSink<RE::TESCellFullyLoadedEvent>(this);
	cellSinkRegistered = false;
}

RE::BSEventNotifyControl SnowDeformation::ProcessEvent(
	const RE::TESCellFullyLoadedEvent*               a_event,
	RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*)
{
	// Event thread == main thread → engine object creation + scene-graph mutation
	// here are safe.  Prune stale/unloaded cells first, then build the new one.
	if (loaded && settings.Enable) {
		PruneUnloadedAnchoredCells();
		if (a_event && a_event->cell)
			BuildCellAnchoredSnow(a_event->cell);
	}
	return RE::BSEventNotifyControl::kContinue;
}

RE::NiNode* SnowDeformation::CreateSnowFadeNodeWrapper()
{
	if (!REL::Module::IsAE())
		return nullptr;

	// BSFadeNode has no CL-NG Create(); allocate the engine's AE size (0x158 — a
	// multi-runtime sizeof() under-allocates and corrupts the heap), zero it (the
	// ctor doesn't init every byte), then run the AE ctor.
	static const REL::Relocation<RE::BSFadeNode* (RE::BSFadeNode*)>
		BSFadeNode_Ctor{ REL::Offset(0x1479A10) };
	constexpr std::size_t kBSFadeNodeSize_AE = 0x158;

	auto* mem = RE::malloc(kBSFadeNodeSize_AE);
	if (!mem)
		return nullptr;
	std::memset(mem, 0, kBSFadeNodeSize_AE);
	auto* fade = BSFadeNode_Ctor(static_cast<RE::BSFadeNode*>(mem));
	return static_cast<RE::NiNode*>(fade);
}

void SnowDeformation::BuildCellAnchoredSnow(RE::TESObjectCELL* a_cell)
{
	if (!a_cell || a_cell->IsInteriorCell() || !REL::Module::IsAE())
		return;

	const RE::FormID formID = a_cell->GetFormID();

	auto* loadedData = a_cell->GetRuntimeData().loadedData;
	auto* cellNode   = loadedData ? loadedData->cell3D.get() : nullptr;
	if (!cellNode)
		return;

	std::lock_guard<std::mutex> lk(snowMeshMutex);

	// Staleness: same cell3D already anchored → done; different → rebuild.
	if (auto it = anchoredCells.find(formID); it != anchoredCells.end()) {
		if (it->second.cellNode.get() == cellNode)
			return;
		CleanupAnchoredCell(formID);
	}

	EnsureSnowTexturesLoaded();
	if (!snowDiffuseTexture || !snowNormalTexture)
		return;

	const auto* coords = a_cell->GetCoordinates();
	if (!coords)
		return;
	const float cellOriginX = static_cast<float>(coords->cellX) * CELL_SIZE;
	const float cellOriginY = static_cast<float>(coords->cellY) * CELL_SIZE;

	auto* wrapper = CreateSnowFadeNodeWrapper();
	if (!wrapper) {
		logger::warn("[SnowDeformation] cell-anchor: BSFadeNode alloc failed (cell {:08X})", formID);
		return;
	}
	wrapper->name = "CS_CellSnow_Wrapper";

	// Wrapper at the cell origin XY, Z=0.  Child quad meshes carry the quad offset
	// in local XY; each vertex's Z is the ABSOLUTE draped world height.
	RE::NiTransform wrapperWorld{};
	wrapperWorld.translate = RE::NiPoint3{ cellOriginX, cellOriginY, 0.0f };
	wrapper->local = cellNode->world.Invert() * wrapperWorld;

	auto*                        tes = RE::TES::GetSingleton();
	std::array<float, LAND_VERTS> heights{};
	int                          builtQuads = 0;
	eastl::vector<QuadMesh>      quads;  // captured for per-frame deformation

	for (int qy = 0; qy < 2; ++qy) {
		for (int qx = 0; qx < 2; ++qx) {
			const float quadOriginX = cellOriginX + qx * LAND_QUAD_SIZE;
			const float quadOriginY = cellOriginY + qy * LAND_QUAD_SIZE;

			bool anyValid = false;
			for (int row = 0; row < LAND_VERTS_PER_SIDE; ++row) {
				for (int col = 0; col < LAND_VERTS_PER_SIDE; ++col) {
					const int   idx = row * LAND_VERTS_PER_SIDE + col;
					const float wx  = quadOriginX + col * LAND_VERT_SPACING;
					const float wy  = quadOriginY + row * LAND_VERT_SPACING;

					float         rz;
					RE::NiPoint3  rn{};
					RE::COL_LAYER rl = RE::COL_LAYER::kUnidentified;

					// Phase A — TERRAIN layer.  Base: drape the LAND terrain.  Then cut
					// where water / a steep face / an OBJECT static (roof, rock-top) sits
					// above the terrain.  Object statics are bare here (the Phase-B
					// per-material generator caps them); cutting under roofs is exactly the
					// "occluded spots" behaviour.
					float      terrainZ    = 0.0f;
					const bool haveTerrain = tes && tes->GetLandHeight(RE::NiPoint3{ wx, wy, 0.0f }, terrainZ);
					float      surfZ       = haveTerrain ? (terrainZ + settings.SnowLayerDepth) : DEAD_Z;

					if (PickHavokRay(wx, wy, rz, rn, rl)) {
						if (rl == RE::COL_LAYER::kWater) {
							surfZ = DEAD_Z;  // no snow over water
						} else if (IsSnowSurfaceLayer(rl)) {
							if (rn.z < kSlopeCosThreshold) {
								surfZ = DEAD_Z;  // too steep
							} else if (haveTerrain && (rz - terrainZ) > settings.SnowGroundEps) {
								surfZ = DEAD_Z;  // object static above terrain → bare (Phase B caps it)
							} else {
								surfZ = rz + settings.SnowLayerDepth;  // ground-ish surface (terrain/road) → drape it
							}
						}
						// else: actor / clutter / tree (non-whitelisted) → keep the terrain
						// base (snow on the ground beneath the transient/complex occluder).
					}

					heights[idx] = surfZ;
					if (surfZ > DEAD_Z * 0.5f)
						anyValid = true;
				}
			}

			if (!anyValid)
				continue;  // entirely no-snow quad

			auto mesh = BuildSnowQuadMesh(heights.data());
			if (!mesh)
				continue;
			mesh->name              = "CS_CellSnow";
			mesh->local.translate   = RE::NiPoint3{ qx * LAND_QUAD_SIZE, qy * LAND_QUAD_SIZE, 0.0f };
			wrapper->AttachChild(mesh.get());

			QuadMesh qm;
			qm.mesh    = mesh;  // NiPointer — shares ownership with the wrapper
			qm.originX = quadOriginX;
			qm.originY = quadOriginY;
			qm.baseHeights.assign(heights.data(), heights.data() + heights.size());
			quads.push_back(std::move(qm));
			++builtQuads;
		}
	}

	if (builtQuads == 0) {
		RE::NiPointer<RE::NiNode> drop(wrapper);  // never attached → free it
		return;
	}

	cellNode->AttachChild(wrapper);
	RE::NiUpdateData upd{};
	wrapper->Update(upd);

	AnchoredCell rec;
	rec.wrapper  = RE::NiPointer<RE::NiNode>(wrapper);
	rec.cellNode = RE::NiPointer<RE::NiNode>(cellNode);
	rec.quads    = std::move(quads);
	anchoredCells[formID] = std::move(rec);

	logger::info("[SnowDeformation] cell-anchor: cell {:08X} built {} quad(s) at ({:.0f},{:.0f})",
		formID, builtQuads, cellOriginX, cellOriginY);
}

void SnowDeformation::CleanupAnchoredCell(RE::FormID a_formID)
{
	// caller holds snowMeshMutex
	auto it = anchoredCells.find(a_formID);
	if (it == anchoredCells.end())
		return;
	if (auto* w = it->second.wrapper.get()) {
		if (auto* parent = w->parent)
			parent->DetachChild(w);
	}
	anchoredCells.erase(it);
}

void SnowDeformation::PruneUnloadedAnchoredCells()
{
	std::lock_guard<std::mutex> lk(snowMeshMutex);
	for (auto it = anchoredCells.begin(); it != anchoredCells.end();) {
		auto* cell        = RE::TESForm::LookupByID<RE::TESObjectCELL>(it->first);
		auto* loadedData  = cell ? cell->GetRuntimeData().loadedData : nullptr;
		auto* currentNode = loadedData ? loadedData->cell3D.get() : nullptr;
		if (currentNode != it->second.cellNode.get()) {
			if (auto* w = it->second.wrapper.get()) {
				if (auto* parent = w->parent)
					parent->DetachChild(w);
			}
			it = anchoredCells.erase(it);
		} else {
			++it;
		}
	}
}

// =============================================================================
// Build-green stubs — callers (Deferred / FeatureBuffer / Skylighting) are
// removed in the Pass-2 occlusion teardown; the deform field returns in M-B.
// =============================================================================
SnowDeformation::CommonBufferData SnowDeformation::GetCommonBufferData()
{
	CommonBufferData d{};
	d.Enabled             = settings.Enable ? 1u : 0u;
	d.SnowLayerDepth      = settings.SnowLayerDepth;
	d.TessellationScale   = settings.TessellationScale;
	d.TessellationFalloff = settings.TessellationFalloff;
	d.DebugForceDeform    = settings.DebugRipple ? 1u : 0u;

	// Toroidal grid (computed in Prepass) so WorldToGridUV resolves in the HS/DS/CS.
	d.GridWorldSize    = GRID_WORLD_SIZE;
	d.GridCellSize     = GRID_CELL_SIZE;
	d.RcpGridCellSize  = 1.0f / GRID_CELL_SIZE;
	d.PosOffsetX       = posOffsetX;
	d.PosOffsetY       = posOffsetY;
	d.ArrayOriginX     = arrayOriginX;
	d.ArrayOriginY     = arrayOriginY;
	d.ValidMarginX     = static_cast<float>(validMarginX);
	d.ValidMarginY     = static_cast<float>(validMarginY);

	// Deform sim.
	d.SettlingRate = settings.SettlingRate;
	d.DeltaTime    = *globals::game::deltaTime * !globals::game::ui->GameIsPaused();
	return d;
}

void SnowDeformation::DeformationPass()
{
	// Per-frame: settle the persistent deform field from GrassCollision's contact map.
	// Called from Deferred::DeferredPasses. Ping-pongs texSnowDeform; the HS/DS sample
	// the freshest (deformReadIdx) buffer during the snow draw.
	if (!loaded || !settings.Enable)
		return;
	if (!snowDeformCS || !texSnowDeform[0] || !texSnowDeform[1])
		return;

	auto context = globals::d3d::context;
	if (!context)
		return;

	const uint32_t readIdx  = simFrameIndex % 2;
	const uint32_t writeIdx = (simFrameIndex + 1) % 2;

	// cbuffers: b5 SharedData, b6 FeatureData, b12 FrameBuffer.
	ID3D11Buffer* shared[2] = {
		globals::state->sharedDataCB->CB(),
		globals::state->featureDataCB->CB()
	};
	context->CSSetConstantBuffers(5, 2, shared);
	ID3D11Buffer* perFrameBuf = *globals::game::perFrame;
	context->CSSetConstantBuffers(12, 1, &perFrameBuf);

	// inputs: t3 = previous deform, t5 = GrassCollision contact map (t4 unused).
	auto& grassCollision = globals::features::grassCollision;
	ID3D11ShaderResourceView* grassSRV = (grassCollision.loaded && grassCollision.collisionTexture)
		? grassCollision.collisionTexture->srv.get() : nullptr;
	ID3D11ShaderResourceView* srvs[3] = { texSnowDeform[readIdx]->srv.get(), nullptr, grassSRV };
	context->CSSetShaderResources(3, 3, srvs);

	// output: u0 = current deform.
	ID3D11UnorderedAccessView* uav = texSnowDeform[writeIdx]->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

	context->CSSetShader(snowDeformCS.get(), nullptr, 0);
	context->Dispatch(GRID_DIM / 8, GRID_DIM / 8, 1);

	// Unbind so the field can be sampled as an SRV during the draw.
	ID3D11ShaderResourceView*  nullSRVs[3] = {};
	ID3D11UnorderedAccessView* nullUAV     = nullptr;
	context->CSSetShaderResources(3, 3, nullSRVs);
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);

	deformReadIdx = writeIdx;  // freshest buffer for the HS/DS this frame
	simFrameIndex++;
}

bool SnowDeformation::IsRegisteredSnowSlab(const RE::BSGeometry* a_geom) const noexcept
{
	// Called per Lighting draw (render thread) to recognise our snow meshes. Use a
	// try_lock: if the event thread is mid-build holding the mutex, skip injection for
	// this frame rather than stall the render thread.
	if (!a_geom)
		return false;
	std::unique_lock<std::mutex> lk(snowMeshMutex, std::try_to_lock);
	if (!lk.owns_lock())
		return false;
	for (const auto& entry : anchoredCells) {
		for (const auto& q : entry.second.quads) {
			if (q.mesh.get() == a_geom)
				return true;
		}
	}
	return false;
}

// =============================================================================
// Feature interface
// =============================================================================
void SnowDeformation::CompileShaders()
{
	// Standalone shaders compiled outside ShaderCache (it only manages VS/PS/CS via the
	// permutation system). Util::CompileShader auto-defines HULLSHADER / DOMAINSHADER /
	// COMPUTESHADER per target; the HS+DS entry points are both "main", guarded by those
	// defines in SnowTess.hlsl.
	snowTessHS = nullptr;
	snowTessDS = nullptr;
	snowDeformCS = nullptr;

	if (auto* hs = reinterpret_cast<ID3D11HullShader*>(
			Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowTess.hlsl", {}, "hs_5_0")))
		snowTessHS.attach(hs);

	if (auto* ds = reinterpret_cast<ID3D11DomainShader*>(
			Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowTess.hlsl", {}, "ds_5_0")))
		snowTessDS.attach(ds);

	if (auto* cs = reinterpret_cast<ID3D11ComputeShader*>(
			Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowDeformCS.hlsl", {}, "cs_5_0")))
		snowDeformCS.attach(cs);

	if (!snowTessHS || !snowTessDS)
		logger::warn("[Snow Deformation] tessellation HS/DS failed to compile - injection disabled");
	if (!snowDeformCS)
		logger::warn("[Snow Deformation] deform CS failed to compile - deformation disabled");
}

void SnowDeformation::SetupResources()
{
	auto device  = globals::d3d::device;
	auto context = globals::d3d::context;

	if (device) {
		// Deform-field ping-pong: R32_FLOAT (absolute contact Z; full precision, no
		// camera-Z drift across persisted frames). Cleared to NO_CONTACT so untouched
		// snow resolves to zero dent.
		D3D11_TEXTURE2D_DESC texDesc{};
		texDesc.Width      = GRID_DIM;
		texDesc.Height     = GRID_DIM;
		texDesc.MipLevels  = 1;
		texDesc.ArraySize  = 1;
		texDesc.Format     = DXGI_FORMAT_R32_FLOAT;
		texDesc.SampleDesc = { 1, 0 };
		texDesc.Usage      = D3D11_USAGE_DEFAULT;
		texDesc.BindFlags  = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format                    = texDesc.Format;
		srvDesc.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MostDetailedMip = 0;
		srvDesc.Texture2D.MipLevels       = 1;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format             = texDesc.Format;
		uavDesc.ViewDimension      = D3D11_UAV_DIMENSION_TEXTURE2D;
		uavDesc.Texture2D.MipSlice = 0;

		for (int i = 0; i < 2; i++) {
			texSnowDeform[i] = eastl::make_unique<Texture2D>(texDesc,
				i == 0 ? "SnowDeformation::DeformField0" : "SnowDeformation::DeformField1");
			texSnowDeform[i]->CreateSRV(srvDesc);
			texSnowDeform[i]->CreateUAV(uavDesc);
		}

		if (context) {
			const float kClear[4] = { kNoContactZ, kNoContactZ, kNoContactZ, kNoContactZ };
			context->ClearUnorderedAccessViewFloat(texSnowDeform[0]->uav.get(), kClear);
			context->ClearUnorderedAccessViewFloat(texSnowDeform[1]->uav.get(), kClear);
		}

		// Bilinear WRAP sampler for the HS/DS field reads (toroidal addressing).
		D3D11_SAMPLER_DESC sampDesc{};
		sampDesc.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sampDesc.AddressU       = D3D11_TEXTURE_ADDRESS_WRAP;
		sampDesc.AddressV       = D3D11_TEXTURE_ADDRESS_WRAP;
		sampDesc.AddressW       = D3D11_TEXTURE_ADDRESS_WRAP;
		sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
		sampDesc.MinLOD         = 0;
		sampDesc.MaxLOD         = D3D11_FLOAT32_MAX;
		deformSampler = nullptr;
		DX::ThrowIfFailed(device->CreateSamplerState(&sampDesc, deformSampler.put()));
		Util::SetResourceName(deformSampler.get(), "SnowDeformation::DeformSampler");
	}

	CompileShaders();
}

void SnowDeformation::ClearShaderCache()
{
	CompileShaders();
}

void SnowDeformation::Prepass()
{
	// Recompute the camera-centered toroidal grid origin — the single place grid state
	// mutates (GetCommonBufferData is a pure read of it). cellID = round(eyePos/8) matches
	// GrassCollision exactly, so our field texel tc corresponds to its texel tc.
	if (!loaded || !settings.Enable)
		return;

	const auto eyePos  = Util::GetEyePosition(0);
	const int  cellIDX = static_cast<int>(std::round(eyePos.x / GRID_CELL_SIZE));
	const int  cellIDY = static_cast<int>(std::round(eyePos.y / GRID_CELL_SIZE));

	// Cells the camera-centered window scrolled since last frame — the CS uses this to
	// reset newly-exposed texels so persisted dents don't smear onto fresh cells. Zero
	// on the first frame.
	validMarginX = gridInitialized ? (prevCellIDX - cellIDX) : 0;
	validMarginY = gridInitialized ? (prevCellIDY - cellIDY) : 0;
	prevCellIDX = cellIDX;
	prevCellIDY = cellIDY;
	gridInitialized = true;

	arrayOriginX = ((cellIDX - GRID_DIM / 2) % GRID_DIM + GRID_DIM) % GRID_DIM;
	arrayOriginY = ((cellIDY - GRID_DIM / 2) % GRID_DIM + GRID_DIM) % GRID_DIM;
	posOffsetX = cellIDX * GRID_CELL_SIZE - eyePos.x;  // cellOrigin - eyePos, as GrassCollision computes it
	posOffsetY = cellIDY * GRID_CELL_SIZE - eyePos.y;
}

void SnowDeformation::DrawSettings()
{
	ImGui::Checkbox("Enable Snow Deformation", &settings.Enable);
	ImGui::SameLine();
	ImGui::TextDisabled("(raycast-draped snow, rebuilt per cell on load)");

	ImGui::SliderFloat("Snow Layer Depth", &settings.SnowLayerDepth, 0.0f, 64.0f, "%.1f units");
	ImGui::SameLine();
	ImGui::TextDisabled("(how high snow sits above the surface - next cell load)");

	ImGui::SliderFloat("Snow Cut Max Delta", &settings.SnowCutMaxDelta, 16.0f, 512.0f, "%.0f units");
	ImGui::SameLine();
	ImGui::TextDisabled("(cut triangles whose Z-spread exceeds this; lower = more cutting - next cell load)");

	ImGui::SliderFloat("Snow Ground Eps", &settings.SnowGroundEps, 16.0f, 512.0f, "%.0f units");
	ImGui::SameLine();
	ImGui::TextDisabled("(static within this height of terrain = ground/road -> snow; higher = object -> bare - next cell load)");

	ImGui::Separator();
	ImGui::SliderFloat("Tessellation Scale", &settings.TessellationScale, 0.015625f, 1.0f, "%.4f");
	ImGui::SameLine();
	ImGui::TextDisabled("(max GPU subdivision = scale x 64, clamped 1..64, near the camera - live)");
	ImGui::SliderFloat("Tessellation Radius", &settings.TessellationFalloff, 64.0f, 4096.0f, "%.0f units");
	ImGui::SameLine();
	ImGui::TextDisabled("(view-depth radius the snow is densely tessellated within - live)");
	ImGui::Checkbox("Debug: Lift Snow (pipeline test)", &settings.DebugRipple);
	ImGui::SameLine();
	ImGui::TextDisabled("(hard +64u lift instead of the field - unmistakable inject/displace test - live)");

	ImGui::Separator();
	if (ImGui::CollapsingHeader("Debug: Surface Probe")) {
		ImGui::TextWrapped(
			"On-demand Havok downward-raycast capture at the player's position. "
			"Stand somewhere, type a label, click Capture - a single labeled, "
			"delimited block is written to the log (search \"SURFACE PROBE\").");
		ImGui::InputText("Capture label", debugProbeLabel, sizeof(debugProbeLabel));
		if (ImGui::Button("Capture surface probe"))
			CaptureSurfaceProbe(debugProbeLabel);
	}
}

void SnowDeformation::LoadSettings(json& o_json)
{
	settings = o_json;
}

void SnowDeformation::SaveSettings(json& o_json)
{
	o_json = settings;
}

void SnowDeformation::RestoreDefaultSettings()
{
	settings = Settings{};
}

void SnowDeformation::PostPostLoad()
{
	RegisterCellSink();
	Hooks::Install();
}

// =============================================================================
// Hooks — tessellation injection into the engine's snow draw
// =============================================================================
void SnowDeformation::Hooks::BSLightingShader_SetupGeometry::thunk(
	RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);

	// Runs right before each Lighting draw. Flag the snow mesh in the main world pass
	// (state->inWorld excludes the shadow-cascade pass, whose VS output differs and would
	// not match our HS input). The DrawIndexed detour reads + clears this flag.
	auto& snow = globals::features::snowDeformation;
	snow.currentSnowDraw =
		snow.loaded && snow.settings.Enable && snow.snowTessHS && snow.snowTessDS &&
		globals::state->inWorld && Pass && snow.IsRegisteredSnowSlab(Pass->geometry);
}

void STDMETHODCALLTYPE SnowDeformation::Hooks::ID3D11DeviceContext_DrawIndexed::thunk(
	ID3D11DeviceContext* This, UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation)
{
	auto& snow = globals::features::snowDeformation;

	if (snow.currentSnowDraw && snow.snowTessHS && snow.snowTessDS && snow.texSnowDeform[snow.deformReadIdx]) {
		snow.currentSnowDraw = false;

		// All engine state is final at the draw boundary, so the topology swap + HS/DS
		// bind survive to the GPU. HS/DS stages are independent of the engine's VS/PS, so
		// binding their cbuffers here cannot clobber the Lighting shaders.
		D3D11_PRIMITIVE_TOPOLOGY savedTopology;
		This->IAGetPrimitiveTopology(&savedTopology);

		ID3D11Buffer* shared[2] = {
			globals::state->sharedDataCB->CB(),
			globals::state->featureDataCB->CB()
		};
		ID3D11Buffer* perFrameBuf = *globals::game::perFrame;
		This->HSSetConstantBuffers(5, 2, shared);
		This->HSSetConstantBuffers(12, 1, &perFrameBuf);
		This->DSSetConstantBuffers(5, 2, shared);
		This->DSSetConstantBuffers(12, 1, &perFrameBuf);

		// Deform field (freshest buffer) + WRAP sampler on HS (adaptive factor) and DS
		// (displacement). t0/s0 on these stages are independent of the engine's PS slots.
		ID3D11ShaderResourceView* deformSRV  = snow.texSnowDeform[snow.deformReadIdx]->srv.get();
		ID3D11SamplerState*       deformSamp = snow.deformSampler.get();
		This->HSSetShaderResources(0, 1, &deformSRV);
		This->HSSetSamplers(0, 1, &deformSamp);
		This->DSSetShaderResources(0, 1, &deformSRV);
		This->DSSetSamplers(0, 1, &deformSamp);

		This->HSSetShader(snow.snowTessHS.get(), nullptr, 0);
		This->DSSetShader(snow.snowTessDS.get(), nullptr, 0);
		This->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);

		func(This, IndexCount, StartIndexLocation, BaseVertexLocation);

		ID3D11ShaderResourceView* nullSRV = nullptr;
		This->HSSetShaderResources(0, 1, &nullSRV);
		This->DSSetShaderResources(0, 1, &nullSRV);
		This->HSSetShader(nullptr, nullptr, 0);
		This->DSSetShader(nullptr, nullptr, 0);
		This->IASetPrimitiveTopology(savedTopology);
		return;
	}

	snow.currentSnowDraw = false;
	func(This, IndexCount, StartIndexLocation, BaseVertexLocation);
}

void SnowDeformation::Hooks::Install()
{
	// SetupGeometry vfunc (the DrawIndexed detour is installed in Globals.cpp::InstallD3DHooks,
	// which has the live context, gated on snowDeformation.loaded).
	stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	logger::info("[Snow Deformation] Installed BSLightingShader::SetupGeometry hook");
}
