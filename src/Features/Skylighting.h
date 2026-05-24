#pragma once

struct Skylighting : Feature
{
private:
	static constexpr std::string_view MOD_ID = "139352";

public:
	virtual bool SupportsVR() override { return true; };

	virtual inline std::string GetName() override { return "Skylighting"; }
	virtual inline std::string GetShortName() override { return "Skylighting"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual inline std::string_view GetShaderDefineName() override { return "SKYLIGHTING"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Simulates realistic ambient lighting by calculating sky occlusion and directional lighting, providing more accurate and natural illumination in outdoor environments.",
			{ "Sky occlusion calculation for ambient lighting",
				"Directional skylighting based on environment geometry",
				"Enhanced ambient lighting for outdoor scenes",
				"Support for varying sky illumination intensities",
				"Integration with existing lighting systems" }
		};
	}
	virtual bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	virtual void RestoreDefaultSettings() override;
	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	void CompileComputeShaders();

	virtual void Prepass() override;

	virtual void PostPostLoad() override;

	//////////////////////////////////////////////////////////////////////////////////

	struct Settings
	{
		float MaxZenith = 3.1415926f / 2.f;  // 90 deg
		float MinDiffuseVisibility = 0.1f;
		float MinSpecularVisibility = 0.1f;
	} settings;

	struct SkylightingCB
	{
		REX::W32::XMFLOAT4X4 OcclusionViewProj;
		float4 OcclusionDir;

		float3 PosOffset;  // cell origin in camera model space
		uint _pad0;
		uint ArrayOrigin[3];  // xyz: array origin, w: max accum frames
		uint _pad1;
		int ValidMargin[4];

		float MinDiffuseVisibility;
		float MinSpecularVisibility;
		uint _pad2[2];
	};
	static_assert(sizeof(SkylightingCB) % 16 == 0);

	SkylightingCB GetCommonBufferData(bool a_inWorld);

	// =========================================================================
	// Scene-occlusion publication API
	//   Skylighting owns the top-down scene depth render (texOcclusion +
	//   OcclusionTransform).  These getters publish the data read-only so other
	//   subsystems (e.g. SceneHeight) can consume it without depending on
	//   Skylighting's internals.  No mutation contract — callers must treat
	//   the returned data as a borrowed snapshot.
	//
	//   Returns nullptr SRV when Skylighting is unloaded / texOcclusion isn't
	//   initialized yet.  Consumers should null-check and gracefully degrade.
	// =========================================================================
	[[nodiscard]] ID3D11ShaderResourceView* GetSceneOcclusionSRV() const
	{
		return texOcclusion ? texOcclusion->srv.get() : nullptr;
	}

	[[nodiscard]] const REX::W32::XMFLOAT4X4& GetSceneOcclusionTransform() const
	{
		return OcclusionTransform;
	}

	[[nodiscard]] float GetSceneOcclusionCoverage() const
	{
		return occlusionDistance;
	}

	// =========================================================================
	// Clean scene-depth publication API (keystone for SceneHeight / snow)
	//   `texOcclusion` above is JITTERED off-nadir for Skylighting's own TAA, which
	//   makes it useless as a heightfield source (the snow feature needs a stable,
	//   axis-aligned top-down depth it can inverse-project debuggably).  So we run a
	//   SECOND top-down render with a forced straight-down (zero-jitter) projection
	//   into our own `texSceneDepth`, gated to once per cell change.  Consumers read
	//   the SRV + the (axis-aligned) transform exactly like the occlusion getters.
	//
	//   Trigger a refresh via QueueSceneDepthRefresh() (SceneHeight calls this on
	//   cell change).  The render fires at the tail of RenderOcclusion, where the
	//   engine's precip-render machinery is already set up.
	// =========================================================================
	[[nodiscard]] ID3D11ShaderResourceView* GetSceneDepthSRV() const
	{
		return texSceneDepth ? texSceneDepth->srv.get() : nullptr;
	}

	[[nodiscard]] const REX::W32::XMFLOAT4X4& GetSceneDepthTransform() const
	{
		return SceneDepthTransform;
	}

	void QueueSceneDepthRefresh() { sceneDepthRefreshQueued = true; }

	// True between a queued refresh and the render that fulfils it.  Consumers
	// (SnowMaskCS dispatch) wait for this to clear so they never sample a stale or
	// uninitialized texSceneDepth.
	[[nodiscard]] bool IsSceneDepthRefreshPending() const { return sceneDepthRefreshQueued; }

	winrt::com_ptr<ID3D11SamplerState> comparisonSampler = nullptr;

	Texture2D* texOcclusion = nullptr;
	Texture2D* texSceneDepth = nullptr;  // clean (zero-jitter) top-down depth for SceneHeight
	Texture3D* texProbeArray = nullptr;
	Texture3D* texAccumFramesArray = nullptr;

	winrt::com_ptr<ID3D11ComputeShader> probeUpdateCompute = nullptr;

	// misc parameters
	uint probeArrayDims[3] = { 256, 256, 128 };
	float occlusionDistance = 10000.f;

	// cached variables
	bool queuedResetSkylighting = true;
	bool inOcclusion = false;
	REX::W32::XMFLOAT4X4 OcclusionTransform;
	float4 OcclusionDir;
	uint frameCount = 0;

	// Clean scene-depth render state (see GetSceneDepthSRV API above).
	REX::W32::XMFLOAT4X4 SceneDepthTransform{};
	bool                 sceneDepthRefreshQueued = false;

	void ResetSkylighting();

	std::chrono::time_point<std::chrono::system_clock> lastUpdateTimer = std::chrono::system_clock::now();

	//////////////////////////////////////////////////////////////////////////////////

	// Hooks
	struct BSLightingShaderProperty_GetPrecipitationOcclusionMapRenderPassesImpl
	{
		static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* property, RE::BSGeometry* geometry, uint32_t renderMode, RE::BSGraphics::BSShaderAccumulator* accumulator);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void RenderOcclusion();

	// Renders the loaded scene's top-down depth with a forced straight-down
	// (zero-jitter) projection into `texSceneDepth`, capturing the axis-aligned
	// matrix into `SceneDepthTransform`.  Self-contained mirror of the jittered
	// "Skylighting Mask" block in RenderOcclusion — kept separate so the working
	// occlusion render is untouched.  Called once per queued refresh.
	void RenderSceneDepthClean();

	struct Main_Precipitation_RenderOcclusion
	{
		static void thunk();
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct SetViewFrustum
	{
		static void thunk(RE::NiCamera* a_camera, RE::NiFrustum* a_frustum);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct SetViewFrustumVR
	{
		static void thunk(RE::NiCamera* a_camera, RE::NiFrustum* a_frustum, uint a_eyeIndex);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Event handler
	class MenuOpenCloseEventHandler : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		virtual RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*);

		static bool Register()
		{
			static MenuOpenCloseEventHandler singleton;
			auto ui = globals::game::ui;

			if (!ui) {
				logger::error("UI event source not found");
				return false;
			}

			ui->GetEventSource<RE::MenuOpenCloseEvent>()->AddEventSink(&singleton);

			logger::info("Registered {}", typeid(singleton).name());

			return true;
		}
	};
};
