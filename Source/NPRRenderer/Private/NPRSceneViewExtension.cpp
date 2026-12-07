#include "NPRSceneViewExtension.h"
#include "NPRRendererModule.h"
#include "NPRLightRendering.h"
#include "NPRLightRenderingUtils.h"
#include "SceneRendering.h"
#include "ScenePrivate.h"
#include "SceneRenderTargetParameters.h"
#include "RenderGraphUtils.h"
#include "LightSceneInfo.h"

FNPRSceneViewExtension::FNPRSceneViewExtension(const FAutoRegister& AutoRegister)
	: FSceneViewExtensionBase(AutoRegister)
{
	UE_LOG(LogNPRRenderer, Log, TEXT("NPR SceneViewExtension initialized"));
}

void FNPRSceneViewExtension::SetupNPRShowFlags(FEngineShowFlags& ShowFlags)
{
	// Only disable the engine features NPR replaces; features the passes depend on (Lighting,
	// ReflectionEnvironment, GlobalIllumination) are left as-is and read back by the passes.
	ShowFlags.SetDeferredLighting(false);      // engine direct lighting replaced by NPR light passes
	// MegaLights (r.MegaLights.EnableForProject) takes over local lights: their OcclusionType becomes MegaLights,
	// so the engine allocates no shadow maps for point/spot/rect lights and the NPR passes find no shadow.
	ShowFlags.SetMegaLights(false);
	ShowFlags.SetSubsurfaceScattering(false);  // CustomData.rgb repurposed as NPR shadow color
	// IndirectLightingCache stays ON: the base pass writes GBuffer.IndirectIrradiance from it, which the
	// NPR reflection pass feeds to the compositor to brighten capture reflections on metal (no sky needed).

	// SkyLighting stays as is: turned off, the engine skips the real-time sky capture and its SH, which
	// RenderNPRSkyLight reads, and the sky terms of translucency and fog. Its sky terms on opaque surfaces:
	// PreRenderView_RenderThread().

	// Lumen is disabled per-view in SetupView() (DynamicGlobalIlluminationMethod=None), not via a show flag.
}

void FNPRSceneViewExtension::SetupViewFamily(FSceneViewFamily& InViewFamily)
{
	if (!bEnabled) return;

	SetupNPRShowFlags(InViewFamily.EngineShowFlags);
}

void FNPRSceneViewExtension::SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView)
{
	if (!bEnabled) return;

	// Disable dynamic GI (Lumen/SSGI) for our view. method=None avoids Lumen's cost/side effects while
	// leaving the GlobalIllumination flag on, so IndirectLightingIntensity (the reflection-capture scale)
	// is preserved. Runs after EndFinalPostprocessSettings, so it reaches the view uniform buffer setup.
	InView.FinalPostProcessSettings.DynamicGlobalIlluminationMethod = EDynamicGlobalIlluminationMethod::None;

	// No SSAO: the engine computes it after the base pass (CompositionLighting ProcessAfterBasePass), after the
	// NPR passes in PostRenderBasePassDeferred, and only its own lighting passes read it. A zero intensity
	// makes the engine skip it (ShouldRenderScreenSpaceAmbientOcclusion).
	InView.FinalPostProcessSettings.AmbientOcclusionIntensity = 0.0f;
}

void FNPRSceneViewExtension::PreRenderView_RenderThread(FRDGBuilder& GraphBuilder, FSceneView& InView)
{
	if (!bEnabled) return;

	// The NPR light pass reads at most four CSM cascades, as the engine's forward shading does. With the view limited
	// to four (before the engine sets up its shadows), a light with more cascades splits its whole shadow distance into
	// four instead of rendering cascades no pass reads.
	InView.MaxShadowCascades = FMath::Min(InView.MaxShadowCascades, GMaxForwardShadowCascades);

	// The engine's sky terms stay on for translucency and fog. On opaque surfaces it applies a movable sky light in
	// its reflection pass, which does not run under NPR, so RenderNPRSkyLight is their only sky. A stationary sky
	// light is applied in the opaque deferred base pass instead (FScene::ShouldRenderSkylightInBasePass, cached with
	// the base pass draw commands), whose shaders have the sky only with static lighting allowed or every shader
	// permutation (ENABLE_SKY_LIGHT, BasePassRendering.cpp). There it would add to the NPR sky and light
	// CustomData.rgb, the NPR shadow color, as subsurface color. Then View.SkyLightColor (the sky light color times
	// SkylightScale) is made black, which removes every engine sky term. Forward shading has no GBuffer for the NPR
	// passes, so the engine's sky stays. Runs before the view uniform buffer is set up.
	static const TConsoleVariableData<int32>* CVarSupportAllShaderPermutations =
		IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.SupportAllShaderPermutations"));
	const FScene* Scene = InView.Family->Scene ? InView.Family->Scene->GetRenderScene() : nullptr;
	if (Scene && Scene->bCachedShouldRenderSkylightInBasePass && !IsForwardShadingEnabled(Scene->GetShaderPlatform())
		&& (IsStaticLightingAllowed() || CVarSupportAllShaderPermutations->GetValueOnRenderThread() != 0))
	{
		InView.SkylightScale = FLinearColor::Black;
	}
}

//=============================================================================
// Helper: Collect Visible Lights from Scene
// Mirrors engine's RenderLights light collection logic
//=============================================================================

static void CollectVisibleLights(
	const FScene* Scene,
	const FViewInfo& View,
	TArray<const FLightSceneInfo*, SceneRenderingAllocator>& OutDirectionalLights,
	TArray<const FLightSceneInfo*, SceneRenderingAllocator>& OutLocalLights)
{
	OutDirectionalLights.Reset();
	OutLocalLights.Reset();
	
	if (!Scene)
	{
		return;
	}
	
	// Collect all visible lights (using engine's iterator pattern)
	for (auto LightIt = Scene->Lights.CreateConstIterator(); LightIt; ++LightIt)
	{
		const FLightSceneInfoCompact& LightCompact = *LightIt;
		const FLightSceneInfo* LightSceneInfo = LightCompact.LightSceneInfo;
		
		if (!LightSceneInfo || !NPRLightRenderingUtils::ShouldRenderLight(LightSceneInfo, View))
		{
			continue;
		}
		
		const ELightComponentType LightType = (ELightComponentType)LightSceneInfo->Proxy->GetLightType();
		
		if (LightType == LightType_Directional)
		{
			OutDirectionalLights.Add(LightSceneInfo);
		}
		else
		{
			// Point, Spot, Rect lights
			OutLocalLights.Add(LightSceneInfo);
		}
	}
	
	UE_LOG(LogNPRRenderer, Verbose, TEXT("NPR: Collected %d directional lights, %d local lights"),
		OutDirectionalLights.Num(), OutLocalLights.Num());
}

//=============================================================================
// PC Deferred Implementation - Per-Light Passes (matching engine's RenderLights)
//=============================================================================

void FNPRSceneViewExtension::PostRenderBasePassDeferred_RenderThread(
	FRDGBuilder& GraphBuilder,
	FSceneView& InView,
	const FRenderTargetBindingSlots& RenderTargets,
	TRDGUniformBufferRef<FSceneTextureUniformParameters> /*InSceneTextures*/)
{
	if (!bEnabled) return;

	// Respect the incoming Lighting master flag: when it is off (e.g. unlit / lighting-only viewmodes),
	// the engine does no lighting, so NPR skips its lighting + reflection passes too.
	if (!InView.Family->EngineShowFlags.Lighting) return;

	checkSlow(InView.bIsViewInfo);
	const FViewInfo& View = static_cast<const FViewInfo&>(InView);
	
	// Get Scene
	const FScene* Scene = View.Family->Scene ? View.Family->Scene->GetRenderScene() : nullptr;
	if (!Scene)
	{
		return;
	}
	
	// Create SceneTextures with GBuffer data
	TRDGUniformBufferRef<FSceneTextureUniformParameters> SceneTextures = 
		CreateSceneTextureUniformBuffer(
			GraphBuilder, 
			InView, 
			ESceneTextureSetupMode::GBuffers | ESceneTextureSetupMode::SceneDepth);
	
	if (!SceneTextures)
	{
		return;
	}
	
	// Create MinimalSceneTextures for RenderNPRLight
	FMinimalSceneTextures MinimalSceneTextures;
	MinimalSceneTextures.UniformBuffer = SceneTextures;
	MinimalSceneTextures.Color.Target = RenderTargets[0].GetTexture();
	MinimalSceneTextures.Depth.Target = RenderTargets.DepthStencil.GetTexture();
	
	RDG_EVENT_SCOPE(GraphBuilder, "NPR_Lighting");

	// Shadow mask: light passes write it (max blend, any light brightens), the NPR shadow pass reads it
	// to apply the shadow color from GBuffer.CustomData.rgb. Cleared to 0: fully in shadow, no light yet.
	FRDGTextureRef ShadowMaskTexture = GraphBuilder.CreateTexture(
		NPRLightRendering::GetShadowMaskDesc(MinimalSceneTextures.Color.Target->Desc.Extent), TEXT("NPRShadowMask"));
	AddClearRenderTargetPass(GraphBuilder, ShadowMaskTexture, FLinearColor::Black);

	// Collect visible lights from scene (matching engine's RenderLights)
	TArray<const FLightSceneInfo*, SceneRenderingAllocator> DirectionalLights;
	TArray<const FLightSceneInfo*, SceneRenderingAllocator> LocalLights;
	CollectVisibleLights(Scene, View, DirectionalLights, LocalLights);

	// Null unless the view has primitives outside the default lighting channel
	FRDGTextureRef LightingChannelsTexture = NPRLightRendering::CopyStencilToLightingChannelTexture(
		GraphBuilder, View, MinimalSceneTextures.Depth.Target);

	//=========================================================================
	// Render Directional Lights (Per-light passes like engine)
	// Each pass writes to SceneColor (additive) and ShadowMask (max blend)
	//=========================================================================
	
	for (const FLightSceneInfo* LightSceneInfo : DirectionalLights)
	{
		NPRLightRendering::RenderNPRLight(
			GraphBuilder,
			Scene,
			View,
			MinimalSceneTextures,
			LightSceneInfo,
			LightingChannelsTexture,
			ShadowMaskTexture);
	}
	
	//=========================================================================
	// Render Local Lights (per-light passes, full shadow support)
	//=========================================================================

	for (const FLightSceneInfo* LightSceneInfo : LocalLights)
	{
		NPRLightRendering::RenderNPRLight(
			GraphBuilder,
			Scene,
			View,
			MinimalSceneTextures,
			LightSceneInfo,
			LightingChannelsTexture,
			ShadowMaskTexture);
	}
	
	// NPR shadow: applies the shadow color from GBuffer.CustomData.rgb using the accumulated ShadowMask.
	NPRLightRendering::RenderNPRShadow(
		GraphBuilder,
		View,
		MinimalSceneTextures,
		ShadowMaskTexture);

	// NPR sky light + reflection. Runs last so SSR reflects the fully NPR-lit SceneColor. Sky terms are
	// gated by the show flags: SkyLighting -> sky cubemap, GlobalIllumination -> sky SH diffuse ambient.
	const bool bSkyLightingEnabled = View.Family->EngineShowFlags.SkyLighting;
	const bool bDiffuseAmbientEnabled = View.Family->EngineShowFlags.GlobalIllumination;
	NPRLightRendering::RenderNPRSkyLight(
		GraphBuilder,
		Scene,
		View,
		MinimalSceneTextures,
		bSkyLightingEnabled,
		bDiffuseAmbientEnabled);
}