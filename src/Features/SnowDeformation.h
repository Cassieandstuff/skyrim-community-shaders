#pragma once

#include "Buffer.h"

#include <EASTL/unique_ptr.h>
#include <unordered_map>

// =============================================================================
// Snow Deformation — ONE method (post-untangle fresh rewrite, see the plan file).
//
// Height source : Havok downward raycast (PickHavokRay) → topmost surface Z +
//                 normal + collision LAYER.  Whitelisted surfaces (terrain/static)
//                 are draped on; water → no snow; actors/clutter → LAND fallback;
//                 steep faces (raycast normal) rejected.
// Mesh          : per exterior cell, on TESCellFullyLoadedEvent (collision ready),
//                 four 33×33 draped grids (full cell), wrapped in a BSFadeNode and
//                 anchored to the cell root.  The engine renders/culls/unloads it.
//
// The old occlusion heightfield, the SetupMaterial quad-slab path, and the deform
// CS scaffolding were removed in the untangle.  The deform field (the SnowDeformCS
// shader is retained) is re-wired in M-B for dynamic accumulation/displacement;
// until then DeformationPass / GetCommonBufferData / IsRegisteredSnowSlab are
// build-green stubs (their callers — Deferred / FeatureBuffer / Skylighting — are
// removed in the Pass-2 occlusion teardown).  The previous implementation is
// preserved verbatim under src/Features/_SnowArchive/ for reference.
// =============================================================================
struct SnowDeformation : Feature, public RE::BSTEventSink<RE::TESCellFullyLoadedEvent>
{
public:
	virtual inline std::string      GetName() override { return "Snow Deformation"; }
	virtual inline std::string      GetShortName() override { return "SnowDeformation"; }
	virtual inline std::string_view GetShaderDefineName() override { return "SNOW_DEFORMATION"; }
	virtual std::string_view        GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Snow Deformation drapes a generated snow mesh over terrain and statics. Per loaded "
			"exterior cell it raycasts the topmost surface (Havok), builds a PBR snow mesh that "
			"follows it, and anchors it to the cell so the engine renders it through the standard "
			"chain (shadows, deferred lighting, fog).",
			{ "Height from a downward Havok raycast (terrain + buildings/rocks + surface normal)",
				"No snow over water; actors fall back to terrain; steep faces rejected by slope",
				"33×33 PBR snow grid per cell-quad (BSLightingShaderMaterialPBR, kVertexLighting)",
				"Built on TESCellFullyLoadedEvent, BSFadeNode-anchored to the cell, engine-managed",
				"Snow textures via the engine's BSShaderManager::GetTexture loader",
				"Dynamic deform field (accumulation, footsteps) — M-B" }
		};
	}

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	// -------------------------------------------------------------------------
	// Settings (serialised to JSON)
	// -------------------------------------------------------------------------
	struct Settings
	{
		bool  Enable          = true;
		float SnowLayerDepth   = 8.0f;    // snow sits this far above the draped surface
		float SnowCutMaxDelta  = 100.0f;  // cut triangles whose vertex Z-spread exceeds this (removes roof/tree skirts)
		float SnowGroundEps    = 128.0f;  // a static within this height of the terrain = "ground" (road/path) → snow; higher = an object → bare (Phase B caps it)

		// Tessellation injection (M-B): hull/domain spliced into the engine's Lighting
		// draw of the snow mesh (SnowTess.hlsl). Subdivides + Z-displaces on the GPU
		// while the engine keeps lighting/shadowing/fogging it.
		float TessellationScale   = 0.0625f;  // max tess factor = this * 64 (clamped 1..64)
		float TessellationFalloff = 500.0f;   // distance LOD falloff (reserved)
		float SettlingRate        = 0.5f;     // how fast footprints refill (units/sec = rate * depth)
		bool  DebugRipple         = false;    // procedural ripple fallback (DebugForceDeform) to re-prove the inject path
	};

	// -------------------------------------------------------------------------
	// CommonBufferData — mirrors SnowDeformationSettings in SharedData.hlsli; must
	// stay byte-for-byte identical (FeatureBuffer feeds it to the shared cbuffer).
	// The deform-field rows are dormant defaults until M-B re-wires the deform CS.
	// -------------------------------------------------------------------------
	struct alignas(16) CommonBufferData
	{
		// Row 0
		uint32_t Enabled         = 0;
		float    GridWorldSize   = 0.0f;
		float    GridCellSize    = 0.0f;
		float    RcpGridCellSize = 0.0f;

		// Row 1
		float   PosOffsetX = 0.0f;  // cellOrigin - eyePos (camera-space); matches GrassCollision
		float   PosOffsetY = 0.0f;
		int32_t ArrayOriginX     = 0;
		int32_t ArrayOriginY     = 0;

		// Row 2
		float SnowLayerDepth   = 8.0f;
		float SnowContactDepth = 32.0f;
		float SettlingRate     = 0.5f;
		float RidgeStrength    = 2.0f;

		// Row 3
		float TessellationScale   = 0.0625f;
		float TessellationFalloff = 500.0f;
		float ValidMarginX        = 0.0f;  // camera scroll delta (cells) for the toroidal wrap-reset
		float ValidMarginY        = 0.0f;

		// Row 4
		float    DeltaTime             = 0.0f;
		float    TerrainSurfaceEpsilon = 4.0f;
		uint32_t DebugForceDeform      = 0;
		uint32_t Reserved              = 1;
	};
	STATIC_ASSERT_ALIGNAS_16(CommonBufferData);

	// -------------------------------------------------------------------------
	// State
	// -------------------------------------------------------------------------
	Settings settings;

	// Snow PBR textures, lazily loaded once via the engine's refcount-shared cache
	// (BSShaderManager::GetTexture). Shared across every snow mesh.
	RE::NiPointer<RE::NiSourceTexture> snowDiffuseTexture;
	RE::NiPointer<RE::NiSourceTexture> snowNormalTexture;
	RE::NiPointer<RE::NiSourceTexture> snowRmaosTexture;

	// -------------------------------------------------------------------------
	// Tessellation injection resources (hull/domain spliced into the engine's
	// Lighting draw of the snow mesh; see SnowTess.hlsl + the DrawIndexed detour).
	// -------------------------------------------------------------------------
	winrt::com_ptr<ID3D11HullShader>   snowTessHS;
	winrt::com_ptr<ID3D11DomainShader> snowTessDS;
	// Set by the SetupGeometry hook (snow geometry + main world pass), read + cleared
	// by the DrawIndexed detour. Single-threaded render path, so a plain bool is fine.
	bool                               currentSnowDraw = false;
	void                               CompileShaders();  // HS + DS + the deform CS

	// -------------------------------------------------------------------------
	// Deform field — camera-centered toroidal, persistent. Stores ABSOLUTE contact
	// Z in R32_FLOAT (frame-independent => no camera-Z drift across persisted frames;
	// full precision => no banding). Written by snowDeformCS from GrassCollision's
	// contact map; sampled by the injected HS (adaptive factor) + DS (displacement).
	// -------------------------------------------------------------------------
	eastl::unique_ptr<Texture2D>        texSnowDeform[2];
	winrt::com_ptr<ID3D11SamplerState>  deformSampler;
	winrt::com_ptr<ID3D11ComputeShader> snowDeformCS;
	uint32_t simFrameIndex = 0;
	uint32_t deformReadIdx = 0;  // freshest written buffer; the HS/DS sample this one
	// Toroidal grid params recomputed each frame in Prepass and fed to shaders via
	// snowDeformationSettings; computed identically to GrassCollision (cellID =
	// round(eyePos/8)) so the two grids coincide. PosOffset = cellOrigin - eyePos.
	float    posOffsetX = 0.0f, posOffsetY = 0.0f;
	int32_t  arrayOriginX = 0, arrayOriginY = 0;
	int32_t  prevCellIDX = 0, prevCellIDY = 0;    // last frame's camera cell (wrap-reset delta source)
	int32_t  validMarginX = 0, validMarginY = 0;  // prevCellID - cellID this frame (cells the window scrolled)
	bool     gridInitialized = false;

	// Serialises access to anchoredCells (ProcessEvent = main thread; the
	// IsRegisteredSnowSlab stub may be queried from the render thread → mutable).
	mutable std::mutex snowMeshMutex;

	// -------------------------------------------------------------------------
	// Cell-anchored snow lifecycle
	// -------------------------------------------------------------------------
	// On TESCellFullyLoadedEvent we build one BSFadeNode per exterior cell (holding
	// the cell's draped quad meshes) and anchor it to the cell's 3D root. Lifecycle:
	// staleness (cell reloaded → fresh cell3D) + a prune (cell unloaded) keep
	// anchoredCells bounded so snow truly unloads with the cell.
	// One built quad-mesh + the data to re-displace it per frame
	// (displacedZ = baseHeights[i] + deform-field depth).
	struct QuadMesh
	{
		RE::NiPointer<RE::BSTriShape> mesh;
		eastl::vector<float>          baseHeights;  // LAND_VERTS absolute draped Z (DEAD_Z = no snow)
		float                         originX = 0.0f;
		float                         originY = 0.0f;
	};
	struct AnchoredCell
	{
		RE::NiPointer<RE::NiNode> wrapper;   // the BSFadeNode we created + attached
		RE::NiPointer<RE::NiNode> cellNode;  // cell3D at build time (staleness compare)
		eastl::vector<QuadMesh>   quads;     // per-quad meshes for per-frame deformation
	};
	std::unordered_map<RE::FormID, AnchoredCell> anchoredCells;  // guarded by snowMeshMutex
	bool cellSinkRegistered = false;

	// BSTEventSink<TESCellFullyLoadedEvent>
	RE::BSEventNotifyControl ProcessEvent(
		const RE::TESCellFullyLoadedEvent*               a_event,
		RE::BSTEventSource<RE::TESCellFullyLoadedEvent>* a_source) override;

	void RegisterCellSink();    // idempotent; called from PostPostLoad
	void UnregisterCellSink();

	// Build (or rebuild) cell-anchored draped snow for one fully-loaded exterior
	// cell. Main-thread only (the event thread): engine object creation, per-vertex
	// raycasting, and scene-graph attach all happen here.
	void BuildCellAnchoredSnow(RE::TESObjectCELL* a_cell);

	// Detach the wrapper + drop our refs for one cell. Caller holds snowMeshMutex.
	void CleanupAnchoredCell(RE::FormID a_formID);

	// GC: drop entries whose cell unloaded or reloaded. Runs on the event thread
	// (per cell-load) so all scene-graph mutation stays main-thread.
	void PruneUnloadedAnchoredCells();

	// Allocate + construct a BSFadeNode wrapper. AE-only (manual alloc at the engine
	// 0x158 size + ctor @ REL::Offset(0x1479A10); BSFadeNode has no CL-NG Create()).
	[[nodiscard]] static RE::NiNode* CreateSnowFadeNodeWrapper();

	// -------------------------------------------------------------------------
	// Havok surface raycast (the height source)
	// -------------------------------------------------------------------------
	// Downward raycast at a world XY → topmost surface Z + world-space normal +
	// collision LAYER. Convention pinned by the M-A.1 probes: Skyrim Z-up, inputs
	// scaled by bhkWorld::GetWorldScale(), cast as rayInput.from + rayInput.to, via
	// the cross-runtime virtual PickObject. The caller inspects the layer
	// (IsSnowSurfaceLayer) and falls back to GetLandHeight for actor/clutter hits.
	[[nodiscard]] static bool PickHavokRay(float a_worldX, float a_worldY,
		float& a_outZ, RE::NiPoint3& a_outNormal, RE::COL_LAYER& a_outLayer);

	// Debug: on-demand surface-probe capture (button in DrawSettings) → one labeled,
	// delimited block in the log. char buffer backs the ImGui InputText.
	char debugProbeLabel[64] = "open ground";
	void CaptureSurfaceProbe(const char* a_label);

	// -------------------------------------------------------------------------
	// Mesh build (engine-native; reused verbatim from the archive)
	// -------------------------------------------------------------------------
	// Build a 33×33 PBR snow grid (one cell-quad). a_heights is LAND_VERTS absolute
	// world Z values (the raycast-draped surface + SnowLayerDepth, or DEAD_Z for
	// no-snow vertices → degenerate/invisible triangles). Returns ready for attach.
	RE::NiPointer<RE::BSTriShape> BuildSnowQuadMesh(const float* a_heights);

	// Engine canonical texture loader (BSShaderManager::GetTexture). AE-only.
	static RE::NiPointer<RE::NiSourceTexture> LoadEngineTexture(const char* a_dataRelativePath);

	// Lazy-load the snow PBR texture set into snow{Diffuse,Normal,Rmaos}Texture.
	void EnsureSnowTexturesLoaded();

	// -------------------------------------------------------------------------
	// Build-green stubs for the Pass-2 occlusion teardown (callers removed then).
	// -------------------------------------------------------------------------
	CommonBufferData                  GetCommonBufferData();                              // FeatureBuffer cbuffer
	void                              DeformationPass();                                  // Deferred (deform CS → M-B)
	[[nodiscard]] bool                IsRegisteredSnowSlab(const RE::BSGeometry* geom) const noexcept;  // Skylighting

	// -------------------------------------------------------------------------
	// Hooks — tessellation injection into the engine's snow draw
	// -------------------------------------------------------------------------
	struct Hooks
	{
		// BSLightingShader::SetupGeometry (vfunc 0x6): runs right before each Lighting
		// draw with the geometry available — flag when the snow mesh is about to draw
		// in the main world pass so the DrawIndexed detour injects tessellation.
		struct BSLightingShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};
		// ID3D11DeviceContext::DrawIndexed (vfunc 12): on the flagged snow draw, swap to
		// patch topology + bind HS/DS (+ their cbuffers), draw, then restore. Installed in
		// Globals.cpp::InstallD3DHooks (needs the live context), gated on .loaded.
		struct ID3D11DeviceContext_DrawIndexed
		{
			static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* This, UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation);
			static inline REL::Relocation<decltype(thunk)> func;
		};
		static void Install();  // installs the SetupGeometry vfunc hook
	};

	// -------------------------------------------------------------------------
	// Feature interface
	// -------------------------------------------------------------------------
	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	virtual void Prepass() override;
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual void PostPostLoad() override;
	virtual bool SupportsVR() override { return false; }
};
