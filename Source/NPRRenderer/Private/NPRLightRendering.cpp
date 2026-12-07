// NPR Light Rendering Implementation
// Based on Engine's LightRendering.cpp RenderLight function
// Uses DeferredLightUniformWrapper to avoid linker errors

#include "NPRLightRendering.h"
#include "DeferredLightUniformWrapper.h"
#include "NPRLightRenderingUtils.h"
#include "NPRRendererModule.h"
#include "SceneRendering.h"
#include "ScenePrivate.h"
#include "SceneRenderTargetParameters.h"
#include "PixelShaderUtils.h"
#include "RenderGraphUtils.h"
#include "PipelineStateCache.h"
#include "CommonRenderResources.h"
#include "LightSceneInfo.h"
#include "HAL/IConsoleManager.h"
#include "PostProcess/SceneFilterRendering.h"  // For DrawRectangle
#include "PostProcess/SceneRenderTargets.h"  // For STENCIL_LIGHTING_CHANNELS_BIT_ID
#include "ScreenPass.h"  // For AddDrawScreenPass
#include "SystemTextures.h"  // For FRDGSystemTextures
#include "RendererUtils.h"  // For FDepthBounds
#include "PSOPrecache.h"  // For FRegisterGlobalPSOCollectorFunction
#include "PSOPrecacheValidation.h"  // For PSO_PRECACHING_VALIDATE
#include "ReflectionEnvironment.h"  // For SetupSkyIrradianceEnvironmentMapConstantsFromSkyIrradiance + FReflectionUniformParameters
#include "ReflectionUniformWrapper.h"  // ReflectionStruct binding wrapper
#include "ReflectionCaptureWrapper.h"  // ReflectionCaptureSM5 binding wrapper
#include "SceneProxies/SkyLightSceneProxy.h"  // For FSkyLightSceneProxy (GetEffectiveLightColor)
#include "Components/SkyLightComponent.h"  // For USkyLightComponent (GetLightColor/Intensity)

// Declared before render-time validation paths that look up this collector.
static const TCHAR* NPRLightPSOCollectorName = TEXT("NPRLightPSOCollector");

// CSM receiver normal offset. The engine's CSM caster slope bias is clamped at
// r.Shadow.ShadowMaxSlopeScaleDepthBias (and Nanite casters get none), so PCF taps self-shadow
// surfaces at grazing light angles (stripes per facet on curved meshes). The shader offsets the lookup
// along the normal by the smallest amount that covers the PCF footprint. See GetCSMNormalOffsetInTexels
// in NPRShadowUtils.ush and Docs/CSM_Normal_Offset.md.
static TAutoConsoleVariable<float> CVarNPRShadowNormalOffsetScale(
	TEXT("r.NPR.Shadow.NormalOffsetScale"),
	1.0f,
	TEXT("Scale of the directional CSM receiver normal offset in the NPR light pass.\n")
	TEXT(" 0: off (engine CSM behaviour)\n")
	TEXT(" 1: smallest offset that removes PCF self-shadowing (default)"),
	ECVF_RenderThreadSafe);

// Sky ambient of NPR pixels: scales the direction-dependent SH bands around their mean over the sphere.
// See NPRGetSkySHAmbient in NPRSkyLightPixelShader.usf.
static TAutoConsoleVariable<float> CVarNPRSkyAmbientDirectionality(
	TEXT("r.NPR.Sky.AmbientDirectionality"),
	0.0f,
	TEXT("Direction dependence of the sky ambient on NPR pixels.\n")
	TEXT(" 0: flat, the sky's mean irradiance for every normal (default)\n")
	TEXT(" 1: per normal, as the engine's sky diffuse"),
	ECVF_RenderThreadSafe);

//=============================================================================
// Shadow Quality Helper (same logic as engine's GetShadowQuality)
//=============================================================================

static uint32 GetNPRShadowQuality()
{
	static IConsoleVariable* CVarShadowQuality = IConsoleManager::Get().FindConsoleVariable(TEXT("r.ShadowQuality"));
	
	int32 Quality = CVarShadowQuality ? CVarShadowQuality->GetInt() : 3;
	
	// Clamp to NPR's supported range: 1-4 (matching SHADOW_QUALITY permutation)
	// Engine uses 0-5, but 0 means off (no shadows) and 5 is same as 4 for PCF
	return FMath::Clamp(Quality, 1, 4);
}

EShaderPermutationPrecacheRequest FNPRDeferredLightPS::ShouldPrecachePermutation(const FGlobalShaderPermutationParameters& Parameters)
{
	FPermutationDomain PermutationVector(Parameters.PermutationId);

	if (PermutationVector.Get<FShadowTypeDim>() != ENPRShadowType::None
		&& PermutationVector.Get<FShadowQualityDim>() != (int32)GetNPRShadowQuality())
	{
		return EShaderPermutationPrecacheRequest::NotPrecached;
	}

	return FGlobalShader::ShouldPrecachePermutation(Parameters);
}

EShaderPermutationPrecacheRequest FNPRSkyLightPS::ShouldPrecachePermutation(const FGlobalShaderPermutationParameters& Parameters)
{
	const FPermutationDomain PermutationVector(Parameters.PermutationId);

	static IConsoleVariable* CVarSSRQuality = IConsoleManager::Get().FindConsoleVariable(TEXT("r.SSR.Quality"));
	const int32 MaxSSRQuality = CVarSSRQuality ? FMath::Clamp(CVarSSRQuality->GetInt(), 0, int32(ESSRQuality::MAX) - 1) : 0;
	if (PermutationVector.Get<FSSRQualityDim>() > MaxSSRQuality)
	{
		return EShaderPermutationPrecacheRequest::NotPrecached;
	}

	return FGlobalShader::ShouldPrecachePermutation(Parameters);
}

//=============================================================================
// Shader Implementation
//=============================================================================

IMPLEMENT_GLOBAL_SHADER(FNPRDeferredLightPS, "/Plugin/NPRRenderer/Private/NPRLightPixelShader.usf", "MainPS", SF_Pixel);
IMPLEMENT_GLOBAL_SHADER(FNPRDeferredShadowPS, "/Plugin/NPRRenderer/Private/NPRShadowPixelShader.usf", "MainPS", SF_Pixel);
IMPLEMENT_GLOBAL_SHADER(FNPRSkyLightPS, "/Plugin/NPRRenderer/Private/NPRSkyLightPixelShader.usf", "MainPS", SF_Pixel);

//=============================================================================
// Lighting channels: the engine's stencil copy (FCopyStencilToLightingChannelsPS in LightRendering.cpp,
// not exported), bound to the engine shader. The engine makes this texture after the base pass hook.
//=============================================================================

class FNPRCopyStencilToLightingChannelsPS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FNPRCopyStencilToLightingChannelsPS);
	SHADER_USE_PARAMETER_STRUCT(FNPRCopyStencilToLightingChannelsPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FViewShaderParameters, View)
		SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture2D<float>, SceneStencilTexture)
		SHADER_PARAMETER(uint32, bStencilHasCastShadowBit)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("STENCIL_LIGHTING_CHANNELS_SHIFT"), STENCIL_LIGHTING_CHANNELS_BIT_ID);
		OutEnvironment.SetRenderTargetOutputFormat(0, PF_R16_UINT);
	}
};

IMPLEMENT_GLOBAL_SHADER(FNPRCopyStencilToLightingChannelsPS, "/Engine/Private/DownsampleDepthPixelShader.usf", "CopyStencilToLightingChannelsPS", SF_Pixel);

//=============================================================================
// Pipeline state, as the engine's SetupLightGraphicsPSOState (no Substrate). Shared by the passes and the
// PSO collector so precached PSOs match the ones drawn with.
//=============================================================================

static void SetupNPRLightGraphicsPSOState(
	bool bIsDirectional,
	bool bCameraInsideLightGeometry,
	bool bReverseCulling,
	FGraphicsPipelineStateInitializer& GraphicsPSOInit)
{
	// RT0 SceneColor: additive. RT1 shadow mask: max, so any light that lights the pixel removes the shadow color.
	GraphicsPSOInit.BlendState = TStaticBlendState<
		CW_RGBA, BO_Add, BF_One, BF_One, BO_Add, BF_One, BF_One,
		CW_RED,  BO_Max, BF_One, BF_One, BO_Max, BF_One, BF_One
	>::GetRHI();
	GraphicsPSOInit.PrimitiveType = PT_TriangleList;
	// The depth bounds test skips the sky (SetDepthBoundsExcludingSky) or the pixels outside a radial light's depth range
	GraphicsPSOInit.bDepthBounds = NPRLightRenderingUtils::UseDepthBoundsTest();

	if (bIsDirectional)
	{
		// Fullscreen pass
		GraphicsPSOInit.BoundShaderState.VertexDeclarationRHI = GFilterVertexDeclaration.VertexDeclarationRHI;
		GraphicsPSOInit.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
		GraphicsPSOInit.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
	}
	else
	{
		// Bounding geometry
		GraphicsPSOInit.BoundShaderState.VertexDeclarationRHI = GetVertexDeclarationFVector4();

		if (bCameraInsideLightGeometry)
		{
			// Back faces, no depth test (engine InternalSetBoundingGeometryRasterizerState)
			GraphicsPSOInit.RasterizerState = bReverseCulling
				? TStaticRasterizerState<FM_Solid, CM_CW>::GetRHI()
				: TStaticRasterizerState<FM_Solid, CM_CCW>::GetRHI();
			GraphicsPSOInit.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
		}
		else
		{
			// Front faces with the depth test, for HiZ rejection
			GraphicsPSOInit.RasterizerState = bReverseCulling
				? TStaticRasterizerState<FM_Solid, CM_CCW>::GetRHI()
				: TStaticRasterizerState<FM_Solid, CM_CW>::GetRHI();
			GraphicsPSOInit.DepthStencilState = TStaticDepthStencilState<false, CF_DepthNearOrEqual>::GetRHI();
		}
	}
}

// Shadow color and sky passes: fullscreen, additive to SceneColor. bDepthBounds: the pass binds scene depth and
// skips the sky (BindDepthForDepthBounds).
static void SetupNPRFullscreenAdditivePSOState(bool bDepthBounds, FGraphicsPipelineStateInitializer& GraphicsPSOInit)
{
	GraphicsPSOInit.BlendState = TStaticBlendState<CW_RGBA, BO_Add, BF_One, BF_One, BO_Add, BF_One, BF_One>::GetRHI();
	GraphicsPSOInit.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
	GraphicsPSOInit.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
	GraphicsPSOInit.bDepthBounds = bDepthBounds;
	GraphicsPSOInit.PrimitiveType = PT_TriangleList;
	GraphicsPSOInit.BoundShaderState.VertexDeclarationRHI = GFilterVertexDeclaration.VertexDeclarationRHI;
}

// The shadow color and sky passes bind scene depth only for the depth bounds test, as the engine's reflection and
// sky pass: without the test, binding it would load depth for nothing on tile-based GPUs.
static bool BindDepthForDepthBounds(const FMinimalSceneTextures& SceneTextures, FRenderTargetBindingSlots& RenderTargets)
{
	if (!NPRLightRenderingUtils::UseDepthBoundsTest())
	{
		return false;
	}
	RenderTargets.DepthStencil = FDepthStencilBinding(SceneTextures.Depth.Target,
		ERenderTargetLoadAction::ELoad, ERenderTargetLoadAction::ELoad, FExclusiveDepthStencil::DepthRead_StencilRead);
	return true;
}

// Fullscreen passes: sky pixels (far plane depth) carry no GBuffer to light, so the depth bounds test skips them before
// the pixel shader reads the GBuffer, as the engine's reflection and sky pass
static void SetDepthBoundsExcludingSky(FRHICommandList& RHICmdList, const FGraphicsPipelineStateInitializer& GraphicsPSOInit)
{
	if (GraphicsPSOInit.bDepthBounds)
	{
		const FDepthBounds::FDepthBoundsValues Values = FDepthBounds::CalculateNearFarDepthExcludingSky();
		RHICmdList.SetDepthBounds(Values.MinDepth, Values.MaxDepth);
	}
}

static void ValidateNPRPSOPrecacheState(const FGraphicsPipelineStateInitializer& GraphicsPSOInit)
{
#if PSO_PRECACHING_VALIDATE
	if (PSOCollectorStats::IsFullPrecachingValidationEnabled())
	{
		static const int32 GlobalPSOCollectorIndex = FGlobalPSOCollectorManager::GetIndex(NPRLightPSOCollectorName);
		PSOCollectorStats::CheckGlobalGraphicsPipelineStateInCache(GraphicsPSOInit, GlobalPSOCollectorIndex);
	}
#endif
}

//=============================================================================
// Internal Render Light - Same structure as engine's InternalRenderLight
// Uses our replicated vertex shader and geometry functions
//=============================================================================

template<typename TShaderType, typename TParametersType>
static void InternalRenderNPRLight(
	FRDGBuilder& GraphBuilder,
	const FScene* Scene,
	const FViewInfo& View,
	const FLightSceneInfo* LightSceneInfo,
	TShaderType& PixelShader,
	TParametersType* PassParameters,
	const TCHAR* ShaderName)
{
	const FLightSceneProxy* RESTRICT LightProxy = LightSceneInfo->Proxy;
	const FSphere LightBounds = LightProxy->GetBoundingSphere();
	const ELightComponentType LightType = (ELightComponentType)LightProxy->GetLightType();
	const bool bIsDirectional = (LightType == LightType_Directional);

	GraphBuilder.AddPass(
		RDG_EVENT_NAME("%s: %s", ShaderName, *LightProxy->GetOwnerNameOrLabel()),
		PassParameters,
		ERDGPassFlags::Raster,
		[Scene, &View, PixelShader, LightSceneInfo, PassParameters, LightBounds, bIsDirectional](FRDGAsyncTask, FRHICommandList& RHICmdList)
	{
		FGraphicsPipelineStateInitializer GraphicsPSOInit;
		RHICmdList.ApplyCachedRenderTargets(GraphicsPSOInit);

		const bool bCameraInsideLightGeometry = bIsDirectional ? false :
			((FVector(View.ViewMatrices.GetViewOrigin()) - LightBounds.Center).SizeSquared() < FMath::Square(LightBounds.W * 1.05f + View.NearClippingDistance * 2.0f)
			|| !View.IsPerspectiveProjection());

		SetupNPRLightGraphicsPSOState(bIsDirectional, bCameraInsideLightGeometry, View.bReverseCulling, GraphicsPSOInit);

		// Set viewport
		RHICmdList.SetViewport(View.ViewRect.Min.X, View.ViewRect.Min.Y, 0.0f, View.ViewRect.Max.X, View.ViewRect.Max.Y, 1.0f);

		if (bIsDirectional)
		{
			// Directional light - fullscreen pass using our replicated vertex shader
			FNPRDeferredLightVS::FPermutationDomain PermutationVectorVS;
			PermutationVectorVS.Set<FNPRDeferredLightVS::FRadialLight>(false);
			TShaderMapRef<FNPRDeferredLightVS> VertexShader(View.ShaderMap, PermutationVectorVS);

			GraphicsPSOInit.BoundShaderState.VertexShaderRHI = VertexShader.GetVertexShader();
			GraphicsPSOInit.BoundShaderState.PixelShaderRHI = PixelShader.GetPixelShader();
			ValidateNPRPSOPrecacheState(GraphicsPSOInit);

			SetGraphicsPipelineState(RHICmdList, GraphicsPSOInit, 0);
			SetDepthBoundsExcludingSky(RHICmdList, GraphicsPSOInit);

			SetShaderParameters(RHICmdList, VertexShader, VertexShader.GetVertexShader(), PassParameters->VS);
			SetShaderParameters(RHICmdList, PixelShader, PixelShader.GetPixelShader(), PassParameters->PS);

			// Draw fullscreen quad (DrawRectangle signature from SceneFilterRendering.h)
			DrawRectangle(
				RHICmdList,
				0, 0,
				View.ViewRect.Width(), View.ViewRect.Height(),
				View.ViewRect.Min.X, View.ViewRect.Min.Y,
				View.ViewRect.Width(), View.ViewRect.Height(),
				FIntPoint(View.ViewRect.Width(), View.ViewRect.Height()),
				View.GetSceneTexturesConfig().Extent,
				VertexShader,
				EDRF_UseTriangleOptimization);
		}
		else
		{
			// Radial light - stencil geometry pass using our replicated vertex shader
			FNPRDeferredLightVS::FPermutationDomain PermutationVectorVS;
			PermutationVectorVS.Set<FNPRDeferredLightVS::FRadialLight>(true);
			TShaderMapRef<FNPRDeferredLightVS> VertexShader(View.ShaderMap, PermutationVectorVS);

			GraphicsPSOInit.BoundShaderState.VertexShaderRHI = VertexShader.GetVertexShader();
			GraphicsPSOInit.BoundShaderState.PixelShaderRHI = PixelShader.GetPixelShader();
			ValidateNPRPSOPrecacheState(GraphicsPSOInit);

			SetGraphicsPipelineState(RHICmdList, GraphicsPSOInit, 0);

			SetShaderParameters(RHICmdList, VertexShader, VertexShader.GetVertexShader(), PassParameters->VS);
			SetShaderParameters(RHICmdList, PixelShader, PixelShader.GetPixelShader(), PassParameters->PS);

			if (GraphicsPSOInit.bDepthBounds)
			{
				// Reversed Z: far < near. A degenerate range (both ends clamped to the same value) tests nothing,
				// as the engine's InternalRenderLight.
				float NearDepth = 1.0f;
				float FarDepth = 0.0f;
				NPRLightRenderingUtils::CalculateLightNearFarDepthFromBounds(View, LightBounds, NearDepth, FarDepth);
				if (NearDepth <= FarDepth)
				{
					NearDepth = 1.0f;
					FarDepth = 0.0f;
				}
				RHICmdList.SetDepthBounds(FarDepth, NearDepth);
			}

			// Draw stenciling geometry using our replicated geometry (sphere or cone)
			if (LightSceneInfo->Proxy->GetLightType() == LightType_Point ||
				LightSceneInfo->Proxy->GetLightType() == LightType_Rect)
			{
				NPRStencilingGeometry::DrawSphere(RHICmdList);
			}
			else // Spot
			{
				NPRStencilingGeometry::DrawCone(RHICmdList);
			}
		}
	});
}

//=============================================================================
// NPRLightRendering Namespace Implementation
//=============================================================================

namespace NPRLightRendering
{

FRDGTextureDesc GetShadowMaskDesc(FIntPoint Extent)
{
	// One channel, cleared to 0 (no light) before the light passes
	return FRDGTextureDesc::Create2D(Extent, PF_R8, FClearValueBinding::Black, TexCreate_RenderTargetable | TexCreate_ShaderResource);
}

FRDGTextureRef CopyStencilToLightingChannelTexture(
	FRDGBuilder& GraphBuilder,
	const FViewInfo& View,
	FRDGTextureRef SceneDepthTexture)
{
	if (!View.bUsesLightingChannels || !SceneDepthTexture)
	{
		return nullptr;
	}

	const FRDGTextureDesc Desc = FRDGTextureDesc::Create2D(SceneDepthTexture->Desc.Extent, PF_R8_UINT, FClearValueBinding::None, TexCreate_RenderTargetable | TexCreate_ShaderResource);
	FRDGTextureRef LightingChannelsTexture = GraphBuilder.CreateTexture(Desc, TEXT("NPRLightingChannels"));

	auto* PassParameters = GraphBuilder.AllocParameters<FNPRCopyStencilToLightingChannelsPS::FParameters>();
	PassParameters->RenderTargets[0] = FRenderTargetBinding(LightingChannelsTexture, ERenderTargetLoadAction::ENoAction);
	PassParameters->SceneStencilTexture = GraphBuilder.CreateSRV(FRDGTextureSRVDesc::CreateWithPixelFormat(SceneDepthTexture, PF_X24_G8));
	// FViewInfo::GetShaderParameters (not exported)
	PassParameters->View.View = View.ViewUniformBuffer;
	PassParameters->View.InstancedView = View.GetInstancedViewUniformBuffer();
	// The light pass reads only the lighting channel bits
	PassParameters->bStencilHasCastShadowBit = 1;

	TShaderMapRef<FNPRCopyStencilToLightingChannelsPS> PixelShader(View.ShaderMap);
	const FScreenPassTextureViewport Viewport(LightingChannelsTexture, View.ViewRect);
	AddDrawScreenPass(GraphBuilder, RDG_EVENT_NAME("NPRCopyStencilToLightingChannels"), View, Viewport, Viewport, PixelShader, PassParameters);

	return LightingChannelsTexture;
}

void RenderNPRLight(
	FRDGBuilder& GraphBuilder,
	const FScene* Scene,
	const FViewInfo& View,
	const FMinimalSceneTextures& SceneTextures,
	const FLightSceneInfo* LightSceneInfo,
	FRDGTextureRef LightingChannelsTexture,
	FRDGTextureRef ShadowMaskTexture)
{
	// Null check only — ShouldRenderLight already called by CollectVisibleLights
	if (!LightSceneInfo)
	{
		return;
	}

	const FLightSceneProxy* RESTRICT LightProxy = LightSceneInfo->Proxy;
	const ELightComponentType LightType = (ELightComponentType)LightProxy->GetLightType();
	const bool bIsRadial = LightType != LightType_Directional;

	// Whole-scene shadow of the light for View: the CSM cascades of a directional light (ShadowInfo = cascade 0),
	// or the shadow of a point/spot/rect light
	const FProjectedShadowInfo* ShadowInfo = nullptr;
	TArray<const FProjectedShadowInfo*, TInlineAllocator<4>> CSMCascades;
	float ShadowFadeAlpha = 0.0f;
	{
		ISceneRenderer* SceneRendererInterface = View.Family->GetSceneRenderer();
		if (SceneRendererInterface)
		{
			FSceneRenderer* SceneRenderer = static_cast<FSceneRenderer*>(SceneRendererInterface);
			if (LightSceneInfo->Id.GetIndex() < SceneRenderer->VisibleLightInfos.Num())
			{
				const FVisibleLightInfo& VisibleLightInfo = SceneRenderer->VisibleLightInfos[LightSceneInfo->Id];
				if (!bIsRadial)
				{
					NPRLightRenderingUtils::GetAllWholeSceneDirectionalShadows(View, VisibleLightInfo, CSMCascades);
					if (CSMCascades.Num() > 0)
					{
						ShadowInfo = CSMCascades[0];
					}
				}
				else
				{
					ShadowInfo = NPRLightRenderingUtils::GetFirstWholeSceneShadowForLight(VisibleLightInfo);
				}
			}

			// Fade alpha of the shadow in this view (FadeAlphas is indexed like the renderer's views). As the
			// engine's shadow projection, a shadow at or below 1/256 is not applied: the light renders unshadowed.
			const int32 ViewIndex = SceneRenderer->Views.IndexOfByPredicate([&View](const FViewInfo& Candidate) { return &Candidate == &View; });
			if (ShadowInfo && ShadowInfo->FadeAlphas.IsValidIndex(ViewIndex))
			{
				ShadowFadeAlpha = ShadowInfo->FadeAlphas[ViewIndex];
			}
			if (ShadowFadeAlpha <= 1.0f / 256.0f)
			{
				ShadowInfo = nullptr;
				CSMCascades.Reset();
			}
		}
	}

	// Shadow kind, decided once: it selects both the bound parameters and the shader permutation
	const bool bHasShadowDepth = ShadowInfo && ShadowInfo->RenderTargets.DepthTarget;
	const bool bIsPointCubemapShadow = bHasShadowDepth && bIsRadial && ShadowInfo->bOnePassPointLightShadow;
	const bool bIsSpotShadow = bHasShadowDepth && bIsRadial && !ShadowInfo->bOnePassPointLightShadow;
	const bool bIsCSMShadow = bHasShadowDepth && !bIsRadial;

	// Allocate pass parameters (same as engine)
	FNPRRenderLightParameters* PassParameters = GraphBuilder.AllocParameters<FNPRRenderLightParameters>();

	// PS Parameters
	PassParameters->PS.View = View.ViewUniformBuffer;
	PassParameters->PS.SceneTextures = SceneTextures.UniformBuffer;
	
	// Create DeferredLightUniforms uniform buffer using DeferredLightUniformWrapper
	PassParameters->PS.DeferredLightUniforms = CreateDeferredLightUniformBuffer(GraphBuilder, View, *LightSceneInfo);
	
	// Point light cubemap shadow — only for bOnePassPointLightShadow (not Spot)
	// Spot lights use 2D shadow maps bound via CSM infrastructure below
	{
		const FRDGSystemTextures& SystemTextures = FRDGSystemTextures::Get(GraphBuilder);
		FRDGTexture* ShadowDepthTextureValue = bIsPointCubemapShadow
			? GraphBuilder.RegisterExternalTexture(ShadowInfo->RenderTargets.DepthTarget)
			: SystemTextures.BlackDepthCube;
		
		PassParameters->PS.ShadowDepthCubeTexture = ShadowDepthTextureValue;
		PassParameters->PS.ShadowDepthCubeTextureSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp, 0, 0, 0, SCF_Less>::GetRHI();
		
		if (bIsPointCubemapShadow)
		{
			for (int32 i = 0; i < ShadowInfo->OnePassShadowViewProjectionMatrices.Num() && i < 6; i++)
			{
				PassParameters->PS.ShadowViewProjectionMatrices[i] = FMatrix44f(ShadowInfo->OnePassShadowViewProjectionMatrices[i]);
			}
			PassParameters->PS.InvShadowmapResolution = 1.0f / ShadowInfo->ResolutionX;
			// Engine ShadowRendering.h:1621 — FVector3f(DepthBias, SlopeDepthBias, MaxSlopeDepthBias)
			PassParameters->PS.PointLightDepthBias = FVector3f(
				ShadowInfo->GetShaderDepthBias(),
				ShadowInfo->GetShaderSlopeDepthBias(),
				ShadowInfo->GetShaderMaxSlopeDepthBias());
		}
		else
		{
			FMemory::Memzero(PassParameters->PS.ShadowViewProjectionMatrices);
			PassParameters->PS.InvShadowmapResolution = 0.0f;
			PassParameters->PS.PointLightDepthBias = FVector3f(0.03f, 0.0f, 0.0f);
		}
	}
	
	// 2D shadow: directional CSM, or a spot light's single shadow map as cascade 0
	{
		const FRDGSystemTextures& SystemTextures = FRDGSystemTextures::Get(GraphBuilder);
		PassParameters->PS.ShadowDepthTextureSampler = TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();

		// Defaults: no cascade. Unused cascades end at FLT_MAX so cascade selection never reaches them.
		PassParameters->PS.NumCSMCascades = 0;
		PassParameters->PS.CSMCascadeEndDepth = FVector4f(FLT_MAX, FLT_MAX, FLT_MAX, FLT_MAX);
		FMemory::Memzero(PassParameters->PS.CSMTranslatedWorldToShadow);
		FMemory::Memzero(PassParameters->PS.CSMCascadeParams);
		PassParameters->PS.CSMNormalOffsetAxisU = FVector4f(1.0f, 0.0f, 0.0f, 0.0f);
		PassParameters->PS.CSMNormalOffsetAxisV = FVector4f(0.0f, 1.0f, 0.0f, 0.0f);
		PassParameters->PS.CSMNormalOffsetMaxSlope = 0.0f;
		PassParameters->PS.CSMReceiverBias = 1.0f;

		if (bIsCSMShadow || bIsSpotShadow)
		{
			// All cascades of a light share one atlas
			const TArrayView<const FProjectedShadowInfo* const> Shadows = bIsCSMShadow
				? TArrayView<const FProjectedShadowInfo* const>(CSMCascades)
				: TArrayView<const FProjectedShadowInfo* const>(&ShadowInfo, 1);
			PassParameters->PS.ShadowDepthTexture = GraphBuilder.RegisterExternalTexture(Shadows[0]->RenderTargets.DepthTarget);
			const FIntPoint ShadowBufferResolution = Shadows[0]->GetShadowBufferResolution();
			PassParameters->PS.ShadowBufferSize = FVector4f(
				(float)ShadowBufferResolution.X,
				(float)ShadowBufferResolution.Y,
				1.0f / (float)ShadowBufferResolution.X,
				1.0f / (float)ShadowBufferResolution.Y);
			PassParameters->PS.NumCSMCascades = Shadows.Num();

			for (int32 CascadeIdx = 0; CascadeIdx < Shadows.Num(); CascadeIdx++)
			{
				const FProjectedShadowInfo* Shadow = Shadows[CascadeIdx];
				PassParameters->PS.CSMTranslatedWorldToShadow[CascadeIdx] = FMatrix44f(
					NPRLightRenderingUtils::GetTranslatedWorldToShadowMatrix(Shadow, View));
				// ComputeTransitionSize keeps the size above 0, so this stays finite (engine SoftTransitionScale)
				PassParameters->PS.CSMCascadeParams[CascadeIdx].X = 1.0f / NPRLightRenderingUtils::ComputeTransitionSize(Shadow);
			}
			// Same value for all cascades (per light type CVar)
			PassParameters->PS.CSMReceiverBias = NPRLightRenderingUtils::GetShaderReceiverDepthBias(Shadows[0]);
		}
		else
		{
			PassParameters->PS.ShadowDepthTexture = SystemTextures.Black;
			PassParameters->PS.ShadowBufferSize = FVector4f(1, 1, 1, 1);
		}

		if (bIsCSMShadow)
		{
			const int32 NumCascades = CSMCascades.Num();
			const float NormalOffsetScale = FMath::Max(CVarNPRShadowNormalOffsetScale.GetValueOnRenderThread(), 0.0f);
			// Engine caster bias in texels. UpdateShaderDepthBias makes depth bias / texel the same for
			// every cascade with the default CascadeBiasDistribution = 1, and slope bias = depth bias x a
			// per-light factor, so two scalars replace per-cascade values. The smallest ratio is kept:
			// other distributions get a slightly larger offset in some cascades, never self-shadowing.
			float DepthBiasInTexels = FLT_MAX;
			float SlopeBiasInTexels = FLT_MAX;
			for (int32 CascadeIdx = 0; CascadeIdx < NumCascades; CascadeIdx++)
			{
				const FProjectedShadowInfo* Cascade = CSMCascades[CascadeIdx];
				PassParameters->PS.CSMCascadeEndDepth[CascadeIdx] = Cascade->CascadeSettings.SplitFar;

				// Texel: the cascade projects a sphere of radius ShadowBounds.W onto ResolutionX texels
				// (Initializer.Scales = 1/W), so one texel is 2W/Res world units. Caster bias: the shadow
				// depth pass works in depth normalized by (MaxSubjectZ - MinSubjectZ) (see UpdateShaderDepthBias).
				const float TexelSize = FMath::Max(
					2.0f * (float)Cascade->ShadowBounds.W / (float)FMath::Max(Cascade->ResolutionX, 1u), UE_KINDA_SMALL_NUMBER);
				const float DepthRangeInTexels = (Cascade->MaxSubjectZ - Cascade->MinSubjectZ) / TexelSize;
				PassParameters->PS.CSMCascadeParams[CascadeIdx].Y = NormalOffsetScale * TexelSize;
				DepthBiasInTexels = FMath::Min(DepthBiasInTexels, Cascade->GetShaderDepthBias() * DepthRangeInTexels);
				SlopeBiasInTexels = FMath::Min(SlopeBiasInTexels, Cascade->GetShaderSlopeDepthBias() * DepthRangeInTexels);

#if NPR_CSM_BLEND_CASCADES
				// The engine's fade plane: the cascade fades into the next one over [FadePlaneOffset, SplitFar];
				// the last cascade fades out to unshadowed unless static shadowing takes over (length 0)
				const FShadowCascadeSettings& CascadeSettings = Cascade->CascadeSettings;
				if (CascadeSettings.FadePlaneLength > 0)
				{
					PassParameters->PS.CSMCascadeParams[CascadeIdx].Z = CascadeSettings.FadePlaneOffset;
					PassParameters->PS.CSMCascadeParams[CascadeIdx].W = 1.0f / CascadeSettings.FadePlaneLength;
				}
#endif
			}

			// Shadow-map axes, shared by all cascades (same light rotation). TranslatedWorldToView is
			// WorldToLight * FaceMatrix, so columns 0 and 1 are the shadow-map u and v axes.
			const FMatrix& ShadowTranslatedWorldToView = CSMCascades[0]->TranslatedWorldToView;
			// Nanite casters are written without the slope bias. The G-buffer does not say which pixels are
			// Nanite, so while Nanite draws the shadow maps no surface counts on it (non-Nanite surfaces
			// get up to their slope bias of extra offset).
			if (NPRLightRenderingUtils::AreNaniteShadowCastersDrawn(View))
			{
				SlopeBiasInTexels = 0.0f;
			}
			PassParameters->PS.CSMNormalOffsetAxisU = FVector4f(
				FVector3f(ShadowTranslatedWorldToView.GetColumn(0).GetSafeNormal()), DepthBiasInTexels);
			PassParameters->PS.CSMNormalOffsetAxisV = FVector4f(
				FVector3f(ShadowTranslatedWorldToView.GetColumn(1).GetSafeNormal()), SlopeBiasInTexels);
			PassParameters->PS.CSMNormalOffsetMaxSlope = CSMCascades[0]->GetShaderMaxSlopeDepthBias();
		}
	}
	
	// Shadow post-processing parameters (same as engine's ShadowProjectionPixelShader.usf)
	{
		// ShadowSharpen: from LightProxy->GetShadowSharpen() * 7.0f + 1.0f
		// Engine (ShadowRendering.h line 1299): LightProxy.GetShadowSharpen() * 7.0f + 1.0f
		// Default ShadowSharpen on light is 0.0, so default shader value is 1.0
		// Shader: Shadow = saturate((Shadow - 0.5) * ShadowSharpen + 0.5)
		PassParameters->PS.ShadowSharpen = LightProxy->GetShadowSharpen() * 7.0f + 1.0f;

		// Engine: FadedShadow = lerp(1, Shadow, FadeAlphas[ViewIndex])
		PassParameters->PS.ShadowFadeFraction = ShadowFadeAlpha;
	}

	// Lighting channels: set when View.bUsesLightingChannels (CopyStencilToLightingChannelTexture)
	PassParameters->PS.bLightingChannelEnabled = LightingChannelsTexture != nullptr;
	PassParameters->PS.LightingChannelsTexture = LightingChannelsTexture ? LightingChannelsTexture : GSystemTextures.GetZeroUIntDummy(GraphBuilder);

	// Atmosphere transmittance and cloud shadow of a directional light, as the engine's GetDeferredLightPSParameters
	PassParameters->PS.bAtmosphereTransmittanceEnabled = !bIsRadial && NPRLightRenderingUtils::IsLightAtmospherePerPixelTransmittanceEnabled(Scene, View, LightSceneInfo);
	PassParameters->PS.bCloudShadowEnabled = NPRLightRenderingUtils::SetupLightCloudTransmittanceParameters(
		GraphBuilder, bIsRadial ? nullptr : Scene, View, LightSceneInfo, PassParameters->PS.CloudShadow);

	// Render targets (MRT, blend in SetupNPRLightGraphicsPSOState): RT0 SceneColor, RT1 shadow mask
	PassParameters->PS.RenderTargets[0] = FRenderTargetBinding(SceneTextures.Color.Target, ERenderTargetLoadAction::ELoad);
	PassParameters->PS.RenderTargets[1] = FRenderTargetBinding(ShadowMaskTexture, ERenderTargetLoadAction::ELoad);
	if (SceneTextures.Depth.Target)
	{
		PassParameters->PS.RenderTargets.DepthStencil = FDepthStencilBinding(
			SceneTextures.Depth.Target, 
			ERenderTargetLoadAction::ELoad, 
			ERenderTargetLoadAction::ELoad, 
			FExclusiveDepthStencil::DepthRead_StencilWrite);
	}

	// VS Parameters using our replicated GetParameters functions
	// Note: bBindViewUniform must be true to set VS.View (required by shader)
	if (bIsRadial)
	{
		PassParameters->VS = FNPRDeferredLightVS::GetParameters(View, LightSceneInfo);
	}
	else
	{
		PassParameters->VS = FNPRDeferredLightVS::GetParameters(View);
	}

	// Setup permutation
	FNPRDeferredLightPS::FPermutationDomain PermutationVector;

	// Shadow quality from CVar (r.ShadowQuality)
	// 1: NoFiltering, 2: 1x1 PCF, 3: 3x3 PCF, 4: 5x5 PCF
	PermutationVector.Set<FNPRDeferredLightPS::FShadowQualityDim>(GetNPRShadowQuality());

	// Light source shape
	if (bIsRadial)
	{
		PermutationVector.Set<FNPRDeferredLightPS::FSourceShapeDim>(
			LightProxy->IsRectLight() ? ENPRLightSourceShape::Rect : ENPRLightSourceShape::Capsule);
		PermutationVector.Set<FNPRDeferredLightPS::FSourceTextureDim>(LightProxy->IsRectLight() && LightProxy->HasSourceTexture());
	}
	else
	{
		PermutationVector.Set<FNPRDeferredLightPS::FSourceShapeDim>(ENPRLightSourceShape::Directional);
		PermutationVector.Set<FNPRDeferredLightPS::FSourceTextureDim>(false);
	}
	
	// Shadow type permutation (replaces runtime bUsePointLightShadow / NumCSMCascades check)
	if (bIsPointCubemapShadow)
	{
		PermutationVector.Set<FNPRDeferredLightPS::FShadowTypeDim>(ENPRShadowType::PointCubemap);
	}
	else if (bIsSpotShadow || bIsCSMShadow)
	{
		PermutationVector.Set<FNPRDeferredLightPS::FShadowTypeDim>(ENPRShadowType::Shadow2D);
	}
	else
	{
		PermutationVector.Set<FNPRDeferredLightPS::FShadowTypeDim>(ENPRShadowType::None);
	}

	PermutationVector = FNPRDeferredLightPS::RemapPermutation(PermutationVector);

	// Get shader and render
	TShaderMapRef<FNPRDeferredLightPS> PixelShader(View.ShaderMap, PermutationVector);
	InternalRenderNPRLight(GraphBuilder, Scene, View, LightSceneInfo, PixelShader, PassParameters, TEXT("Light::NPRDeferred"));
}

//=============================================================================
// NPR Shadow Rendering
// Applies NPR shadow color from GBuffer.CustomData.rgb based on ShadowMask.
// Engine's SkyLight pass handles actual sky lighting.
//=============================================================================

void RenderNPRShadow(
	FRDGBuilder& GraphBuilder,
	const FViewInfo& View,
	const FMinimalSceneTextures& SceneTextures,
	FRDGTextureRef ShadowMaskTexture)
{
	// Allocate pass parameters
	FNPRDeferredShadowPassParameters* PassParameters = GraphBuilder.AllocParameters<FNPRDeferredShadowPassParameters>();
	
	// PS parameters
	PassParameters->PS.View = View.ViewUniformBuffer;
	PassParameters->PS.SceneTextures = SceneTextures.UniformBuffer;
	
	// Shadow mask texture (accumulated from light passes with Max blend)
	PassParameters->PS.ShadowMaskTexture = ShadowMaskTexture;
	PassParameters->PS.ShadowMaskSampler = TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
	
	// Render target: additive to SceneColor
	PassParameters->PS.RenderTargets[0] = FRenderTargetBinding(SceneTextures.Color.Target, ERenderTargetLoadAction::ELoad);
	const bool bDepthBounds = BindDepthForDepthBounds(SceneTextures, PassParameters->PS.RenderTargets);
	
	// VS parameters (fullscreen mode)
	PassParameters->VS = FNPRDeferredLightVS::GetParameters(View);
	
	// Get pixel shader
	TShaderMapRef<FNPRDeferredShadowPS> PixelShader(View.ShaderMap);

	GraphBuilder.AddPass(
		RDG_EVENT_NAME("Shadow::NPRDeferred"),
		PassParameters,
		ERDGPassFlags::Raster,
		[&View, PixelShader, PassParameters, bDepthBounds](FRDGAsyncTask, FRHICommandList& RHICmdList)
	{
		FGraphicsPipelineStateInitializer GraphicsPSOInit;
		RHICmdList.ApplyCachedRenderTargets(GraphicsPSOInit);
		SetupNPRFullscreenAdditivePSOState(bDepthBounds, GraphicsPSOInit);

		// Vertex shader (fullscreen mode)
		FNPRDeferredLightVS::FPermutationDomain PermutationVectorVS;
		PermutationVectorVS.Set<FNPRDeferredLightVS::FRadialLight>(false);
		TShaderMapRef<FNPRDeferredLightVS> VertexShader(View.ShaderMap, PermutationVectorVS);

		GraphicsPSOInit.BoundShaderState.VertexShaderRHI = VertexShader.GetVertexShader();
		GraphicsPSOInit.BoundShaderState.PixelShaderRHI = PixelShader.GetPixelShader();
		ValidateNPRPSOPrecacheState(GraphicsPSOInit);

		SetGraphicsPipelineState(RHICmdList, GraphicsPSOInit, 0);
		SetDepthBoundsExcludingSky(RHICmdList, GraphicsPSOInit);
		
		RHICmdList.SetViewport(View.ViewRect.Min.X, View.ViewRect.Min.Y, 0.0f, View.ViewRect.Max.X, View.ViewRect.Max.Y, 1.0f);
		
		SetShaderParameters(RHICmdList, VertexShader, VertexShader.GetVertexShader(), PassParameters->VS);
		SetShaderParameters(RHICmdList, PixelShader, PixelShader.GetPixelShader(), PassParameters->PS);
		
		// Draw fullscreen quad
		DrawRectangle(
			RHICmdList,
			0, 0,
			View.ViewRect.Width(), View.ViewRect.Height(),
			View.ViewRect.Min.X, View.ViewRect.Min.Y,
			View.ViewRect.Width(), View.ViewRect.Height(),
			FIntPoint(View.ViewRect.Width(), View.ViewRect.Height()),
			View.GetSceneTexturesConfig().Extent,
			VertexShader,
			EDRF_UseTriangleOptimization);
	});
}

//=============================================================================
// NPR Sky Light + Reflection
// NPR-dedicated replacement for the engine's PBR sky pass. Sky data is sourced from the SkyLight
// proxy and the scene's sky capture, and tinted without the view's SkylightScale
// (FNPRSceneViewExtension::PreRenderView_RenderThread).
//=============================================================================

//=============================================================================
// Replicates the engine's (non-exported) SetupReflectionUniformParameters (IndirectLightRendering.cpp).
// Feeds CompositeReflectionCapturesAndSkylightTWS in the sky/reflection shader.
//=============================================================================

static void NPRSetupReflectionUniformParameters(FRDGBuilder& GraphBuilder, const FViewInfo& View, FReflectionUniformParameters& OutParameters)
{
	const FScene* Scene = (const FScene*)View.Family->Scene;

	FRHITexture* SkyLightTextureResource = nullptr;
	FSamplerStateRHIRef SkyLightCubemapSampler = TStaticSamplerState<SF_Trilinear>::GetRHI();
	FTexture* SkyLightBlendDestinationTextureResource = GBlackTextureCube;
	float ApplySkyLightMask = 0;
	float BlendFraction = 0;
	bool bSkyLightIsDynamic = false;
	ERDGTextureFlags SkyLightTextureFlags = ERDGTextureFlags::None;

	// Replicates FScene::CanSampleSkyLightRealTimeCaptureData() (not exported) — same as RenderNPRSkyLight.
	const FSkyLightSceneProxy* Sky = Scene ? Scene->SkyLight : nullptr;
	const bool bRealTimeCaptureReady = Sky && Sky->bRealTimeCaptureEnabled && Scene->ConvolvedSkyRenderTargetReadyIndex >= 0;

	if (Sky && (Sky->ProcessedTexture || bRealTimeCaptureReady) && View.Family->EngineShowFlags.SkyLighting)
	{
		const FSkyLightSceneProxy& SkyLight = *Sky;

		if (bRealTimeCaptureReady)
		{
			SkyLightTextureResource = Scene->ConvolvedSkyRenderTarget[Scene->ConvolvedSkyRenderTargetReadyIndex]->GetRHI();
		}
		else if (SkyLight.ProcessedTexture)
		{
			SkyLightTextureResource = SkyLight.ProcessedTexture->TextureRHI;
			SkyLightCubemapSampler = SkyLight.ProcessedTexture->SamplerStateRHI;
			BlendFraction = SkyLight.BlendFraction;

			if (SkyLight.BlendFraction > 0.0f && SkyLight.BlendDestinationProcessedTexture)
			{
				if (SkyLight.BlendFraction < 1.0f)
				{
					SkyLightBlendDestinationTextureResource = SkyLight.BlendDestinationProcessedTexture;
				}
				else
				{
					SkyLightTextureResource = SkyLight.BlendDestinationProcessedTexture->TextureRHI;
					SkyLightCubemapSampler = SkyLight.ProcessedTexture->SamplerStateRHI;
					BlendFraction = 0;
				}
			}

			SkyLightTextureFlags = ERDGTextureFlags::SkipTracking;
		}

		ApplySkyLightMask = 1;
		bSkyLightIsDynamic = !SkyLight.bHasStaticLighting && !SkyLight.bWantsStaticShadowing;
	}

	FRDGTextureRef SkyLightTexture = nullptr;
	if (SkyLightTextureResource)
	{
		SkyLightTexture = RegisterExternalTexture(GraphBuilder, SkyLightTextureResource, TEXT("NPRReflectionSkyLightTexture"), SkyLightTextureFlags);
	}
	else
	{
		SkyLightTexture = GSystemTextures.GetCubeBlackDummy(GraphBuilder);
	}

	const int32 CubemapWidth = SkyLightTexture->Desc.Extent.X;
	const float SkyMipCount = FMath::Log2(static_cast<float>(FMath::Max(CubemapWidth, 1))) + 1.0f;

	OutParameters.SkyLightCubemap = SkyLightTexture;
	OutParameters.SkyLightCubemapSampler = SkyLightCubemapSampler;
	OutParameters.SkyLightBlendDestinationCubemap = SkyLightBlendDestinationTextureResource->TextureRHI;
	OutParameters.SkyLightBlendDestinationCubemapSampler = SkyLightBlendDestinationTextureResource->SamplerStateRHI;
	OutParameters.SkyLightParameters = FVector4f(SkyMipCount - 1.0f, ApplySkyLightMask, bSkyLightIsDynamic ? 1.0f : 0.0f, BlendFraction);

	FRHITexture* CubeArrayTexture = SupportsTextureCubeArray(View.FeatureLevel) ? GBlackCubeArrayTexture->TextureRHI : GBlackTextureCube->TextureRHI;
	if (View.Family->EngineShowFlags.ReflectionEnvironment
		&& SupportsTextureCubeArray(View.FeatureLevel)
		&& Scene
		&& Scene->ReflectionSceneData.CubemapArray.IsValid()
		&& Scene->ReflectionSceneData.RegisteredReflectionCaptures.Num())
	{
		CubeArrayTexture = Scene->ReflectionSceneData.CubemapArray.GetRenderTarget()->GetRHI();
	}

	OutParameters.ReflectionCubemap = CubeArrayTexture;
	OutParameters.ReflectionCubemapSampler = TStaticSamplerState<SF_Trilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();

	OutParameters.PreIntegratedGF = GSystemTextures.PreintegratedGF->GetRHI();
	OutParameters.PreIntegratedGFSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
}

void RenderNPRSkyLight(
	FRDGBuilder& GraphBuilder,
	const FScene* Scene,
	const FViewInfo& View,
	const FMinimalSceneTextures& SceneTextures,
	bool bSkyLightingEnabled,
	bool bDiffuseAmbientEnabled)
{
	const FSkyLightSceneProxy* Sky = Scene ? Scene->SkyLight : nullptr;

	// The pass always runs (SSR + captures are sky-light independent); the sky terms are gated by binding a
	// black dummy cube / zero SH when disabled. bApplySky -> sky cubemap; bApplyDiffuse -> sky SH ambient.
	const bool bRealTime = Sky && Sky->bRealTimeCaptureEnabled && Scene->ConvolvedSkyRenderTargetReadyIndex >= 0;
	const bool bBaked    = Sky && Sky->ProcessedTexture && Sky->ProcessedTexture->TextureRHI;
	const bool bApplySky     = bSkyLightingEnabled && (bRealTime || bBaked);  // sky cubemap (specular + diffuse source)
	const bool bApplyDiffuse = bApplySky && bDiffuseAmbientEnabled;           // sky SH ambient (indirect)

	FRDGTextureRef SkyCubemap = nullptr;
	FRDGBufferRef SkyIrradianceBuffer = nullptr;
	float SkyMaxMip = 0.0f;

	// Sky cubemap: real (real-time capture or baked proxy) when sky lighting is on, else a black dummy.
	if (bApplySky && bRealTime)
	{
		SkyCubemap = GraphBuilder.RegisterExternalTexture(Scene->ConvolvedSkyRenderTarget[Scene->ConvolvedSkyRenderTargetReadyIndex]);
	}
	else if (bApplySky)
	{
		SkyCubemap = RegisterExternalTexture(GraphBuilder, Sky->ProcessedTexture->TextureRHI, TEXT("NPRSkyCubemap"));
	}
	else
	{
		SkyCubemap = GSystemTextures.GetCubeBlackDummy(GraphBuilder);
	}

	// Sky SH diffuse ambient: bound only when both sky lighting AND indirect lighting are wanted; else zeroed.
	if (bApplyDiffuse && bRealTime)
	{
		SkyIrradianceBuffer = GraphBuilder.RegisterExternalBuffer(Scene->SkyIrradianceEnvironmentMap);
	}
	else if (bApplyDiffuse)
	{
		// Baked: pack CPU SH from the proxy the same way the engine does (helper fills [0..6]; [7] = brightness).
		FVector4f PackedSH[SKY_IRRADIANCE_ENVIRONMENT_MAP_VEC4_COUNT];
		SetupSkyIrradianceEnvironmentMapConstantsFromSkyIrradiance(PackedSH, Sky->IrradianceEnvironmentMap);
		PackedSH[7] = FVector4f(Sky->AverageBrightness, Sky->AverageBrightness, Sky->AverageBrightness, Sky->AverageBrightness);
		SkyIrradianceBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("NPRSkyIrradiance"),
			sizeof(FVector4f), SKY_IRRADIANCE_ENVIRONMENT_MAP_VEC4_COUNT, PackedSH, sizeof(PackedSH));
	}
	else
	{
		FVector4f ZeroSH[SKY_IRRADIANCE_ENVIRONMENT_MAP_VEC4_COUNT];
		FMemory::Memzero(ZeroSH, sizeof(ZeroSH));
		SkyIrradianceBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("NPRSkyIrradianceZero"),
			sizeof(FVector4f), SKY_IRRADIANCE_ENVIRONMENT_MAP_VEC4_COUNT, ZeroSH, sizeof(ZeroSH));
	}

	// Max mip index = Log2(Width) (engine ReflectionStruct.SkyLightParameters.x)
	const int32 CubemapWidth = SkyCubemap->Desc.Extent.X;
	SkyMaxMip = FMath::Log2((float)FMath::Max(CubemapWidth, 1));

	FNPRSkyLightPassParameters* PassParameters = GraphBuilder.AllocParameters<FNPRSkyLightPassParameters>();

	PassParameters->PS.View = View.ViewUniformBuffer;
	PassParameters->PS.SceneTextures = SceneTextures.UniformBuffer;
	PassParameters->PS.NPRSkyIrradiance = GraphBuilder.CreateSRV(SkyIrradianceBuffer);
	PassParameters->PS.NPRSkyCubemap = SkyCubemap;
	PassParameters->PS.NPRSkyCubemapSampler = TStaticSamplerState<SF_Trilinear>::GetRHI();
	PassParameters->PS.NPRSkyMaxMip = SkyMaxMip;

	// Sky tint: the engine's View.SkyLightColor (SceneRendering.cpp) without the view's SkylightScale, which
	// the NPR view extension sets to black under a stationary sky light. A real-time capture stores its
	// cubemap and SH pre-exposed, so the engine divides by the lighting pre-exposure; the view uniform buffer
	// holds that value as RealTimeReflectionCapturePreExposure (EyeAdaptation::GetCachedLightingPreExposure
	// is not exported). 0 when sky lighting is off. Scales both the sky SH diffuse and the sky cubemap reflection.
	FLinearColor SkyColor = FLinearColor::Black;
	if (bApplySky)
	{
		float SkyPreExposureInv = 1.0f;
		if (Sky->bRealTimeCaptureEnabled)
		{
			SkyPreExposureInv = 1.0f / View.CachedViewUniformShaderParameters->RealTimeReflectionCapturePreExposure;
		}
		SkyColor = Sky->GetEffectiveLightColor() * SkyPreExposureInv;
	}
	PassParameters->PS.NPRSkyColor = FVector3f(SkyColor.R, SkyColor.G, SkyColor.B);
	PassParameters->PS.NPRSkyAmbientDirectionality = FMath::Clamp(CVarNPRSkyAmbientDirectionality.GetValueOnRenderThread(), 0.0f, 1.0f);

	// ---- SSR: the engine's ScreenSpaceReflections, bound as RenderScreenSpaceReflections (not exported) binds it ----
	// SSR runs where the engine would trace it (DeferredLighting=false skips the engine's reflection pass, so
	// this is the view's only SSR). HZB is built unconditionally in RenderOcclusion (before the base pass), so
	// it is valid here. The trace follows the engine's SSR quality for the view (FSSRQualityDim, 0 = no SSR: the SSR
	// parameters are unused and left unbound).
	FNPRSkyLightPS::FPermutationDomain PermutationVector;
	PermutationVector.Set<FNPRSkyLightPS::FSSRQualityDim>(0);
	if (View.HZB && NPRLightRenderingUtils::ShouldRenderScreenSpaceReflections(View))
	{
		const ESSRQuality SSRQuality = NPRLightRenderingUtils::GetScreenSpaceReflectionQuality(View);
		PermutationVector.Set<FNPRSkyLightPS::FSSRQualityDim>(int32(SSRQuality));
		PassParameters->PS.SSRParams = NPRLightRenderingUtils::GetScreenSpaceReflectionParams(View, SSRQuality);

		// GetHZBParameters (not exported): the furthest HZB and the values the trace reads
		const FIntPoint HZBExtent = View.HZB->Desc.Extent;
		const float HZBFactorX = (float)View.ViewRect.Width()  / (float)(2 * HZBExtent.X);
		const float HZBFactorY = (float)View.ViewRect.Height() / (float)(2 * HZBExtent.Y);
		FHZBParameters& HZB = PassParameters->PS.HZBParameters;
		HZB.HZBTexture = View.HZB;
		HZB.HZBSampler = TStaticSamplerState<SF_Point>::GetRHI();
		HZB.HZBUvFactorAndInvFactor = FVector4f(HZBFactorX, HZBFactorY, 1.0f / HZBFactorX, 1.0f / HZBFactorY);

		// GetSceneTextureParameters (not exported): the GBuffer the trace decodes, from the scene texture uniform buffer
		const FSceneTextureUniformParameters& SceneTextureUB = *SceneTextures.UniformBuffer->GetContents();
		FSceneTextureParameters& SSRSceneTextures = PassParameters->PS.SSRSceneTextures;
		SSRSceneTextures.SceneDepthTexture = SceneTextureUB.SceneDepthTexture;
		SSRSceneTextures.GBufferATexture = SceneTextureUB.GBufferATexture;
		SSRSceneTextures.GBufferBTexture = SceneTextureUB.GBufferBTexture;
		SSRSceneTextures.GBufferCTexture = SceneTextureUB.GBufferCTexture;
		SSRSceneTextures.GBufferDTexture = SceneTextureUB.GBufferDTexture;
		SSRSceneTextures.GBufferETexture = SceneTextureUB.GBufferETexture;
		SSRSceneTextures.GBufferFTexture = SceneTextureUB.GBufferFTexture;

		// Hit color input as the engine's RenderScreenSpaceReflections (not exported) picks it: the previous frame's
		// SSRInput post-process output, else its TAA/TSR history, with that frame's viewport, which the shader
		// reprojects by the velocity. r.SSR.HalfResSceneColor is not followed: the full-resolution history is read.
		const FPreviousViewInfo& PrevViewInfo = View.PrevViewInfo;
		const FTemporalAAHistory* History = PrevViewInfo.CustomSSRInput.IsValid() ? &PrevViewInfo.CustomSSRInput
			: PrevViewInfo.TemporalAAHistory.IsValid() ? &PrevViewInfo.TemporalAAHistory : nullptr;
		FRDGTextureSRVRef SSRSceneColor = nullptr;
		FIntRect PrevViewRect = View.ViewRect;
		FIntPoint PrevBufferSize = View.GetSceneTexturesConfig().Extent;
		FRDGTextureRef Velocity = FRDGSystemTextures::Get(GraphBuilder).MidGrey;
		float PrevSceneColorPreExposureCorrection = 1.0f;
		if (History)
		{
			FRDGTextureRef HistoryTexture = GraphBuilder.RegisterExternalTexture(History->RT[0]);
			SSRSceneColor = GraphBuilder.CreateSRV(HistoryTexture->Desc.IsTextureArray()
				? FRDGTextureSRVDesc::CreateForSlice(HistoryTexture, History->OutputSliceIndex) : FRDGTextureSRVDesc(HistoryTexture));
			PrevViewRect = History->ViewportRect;
			PrevBufferSize = History->ReferenceBufferSize;
			PrevSceneColorPreExposureCorrection = View.PreExposure / PrevViewInfo.SceneColorPreExposure;
			// Mid grey (no motion) stays when no velocity was rendered yet, as the engine does
			if (HasBeenProduced(View.GetSceneTextures().Velocity))
			{
				Velocity = View.GetSceneTextures().Velocity;
			}
		}
		else
		{
			// Without a history the engine reads this frame's SceneColor, which this pass writes, so read a copy. Copy the
			// full extent: a hit near the view edge can read outside the view rect.
			FRDGTextureRef SceneColorCopy = GraphBuilder.CreateTexture(SceneTextures.Color.Target->Desc, TEXT("NPRSceneColorCopy"));
			AddCopyTexturePass(GraphBuilder, SceneTextures.Color.Target, SceneColorCopy);
			SSRSceneColor = GraphBuilder.CreateSRV(FRDGTextureSRVDesc(SceneColorCopy));
		}
		PassParameters->PS.SceneColor = SSRSceneColor;
		PassParameters->PS.SceneColorSampler = TStaticSamplerState<SF_Point>::GetRHI();
		SSRSceneTextures.GBufferVelocityTexture = Velocity;
		PassParameters->PS.PrevSceneColorPreExposureCorrection = PrevSceneColorPreExposureCorrection;
		PassParameters->PS.PrevScreenPositionScaleBias = FVector4f(
			PrevViewRect.Width() * 0.5f / PrevBufferSize.X,
			-PrevViewRect.Height() * 0.5f / PrevBufferSize.Y,
			(PrevViewRect.Width() * 0.5f + PrevViewRect.Min.X) / PrevBufferSize.X,
			(PrevViewRect.Height() * 0.5f + PrevViewRect.Min.Y) / PrevBufferSize.Y);
	}

	// The engine's EnvBRDF lookup table, bound as its reflection pass binds it
	PassParameters->PS.PreIntegratedGF = GSystemTextures.PreintegratedGF->GetRHI();
	PassParameters->PS.PreIntegratedGFSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();

	// ---- Reflection environment (captures + sky) ----
	// ReflectionStruct: build from scene reflection/sky data (engine's reflection pass is skipped here).
	FReflectionUniformWrapper* ReflectionWrapper = GraphBuilder.AllocParameters<FReflectionUniformWrapper>();
	NPRSetupReflectionUniformParameters(GraphBuilder, View, *ReflectionWrapper);
	PassParameters->PS.ReflectionStruct = GraphBuilder.CreateUniformBuffer(ReflectionWrapper);

	// The reinterpret_casts below rebind the engine's UB refs as our wrapper types (same underlying UB,
	// metadata resolved by name). They are only valid while each wrapper stays layout-identical to the
	// engine struct it inherits — assert that so an engine layout change fails to compile instead of
	// silently mis-binding.
	static_assert(sizeof(FForwardLightUniformWrapper) == sizeof(FForwardLightUniformParameters),
		"FForwardLightUniformWrapper must stay layout-identical to FForwardLightUniformParameters");
	static_assert(sizeof(FReflectionCaptureWrapper) == sizeof(FReflectionCaptureShaderData),
		"FReflectionCaptureWrapper must stay layout-identical to FReflectionCaptureShaderData");

	// ForwardLightStruct: reuse the engine's already-built forward grid UB (holds the per-tile
	// reflection-capture culling grid). Reinterpret to our wrapper type (same UB, metadata by name).
	const TRDGUniformBufferRef<FForwardLightUniformParameters>& EngineFwdUB = View.ForwardLightingResources.ForwardLightUniformBuffer;
	PassParameters->PS.ForwardLightStruct = reinterpret_cast<const TRDGUniformBufferRef<FForwardLightUniformWrapper>&>(EngineFwdUB);

	// ReflectionCaptureSM5: reuse the engine's per-view capture-data UB (built in InitViews,
	// independent of DeferredLighting). Reinterpret to our wrapper type.
	const TUniformBufferRef<FReflectionCaptureShaderData>& EngineCaptureUB = View.ReflectionCaptureUniformBuffer;
	PassParameters->PS.ReflectionCaptureSM5 = reinterpret_cast<const TUniformBufferRef<FReflectionCaptureWrapper>&>(EngineCaptureUB);

	// Additive to SceneColor
	PassParameters->PS.RenderTargets[0] = FRenderTargetBinding(SceneTextures.Color.Target, ERenderTargetLoadAction::ELoad);
	const bool bDepthBounds = BindDepthForDepthBounds(SceneTextures, PassParameters->PS.RenderTargets);

	// VS parameters (fullscreen mode) — reuse directional light VS
	PassParameters->VS = FNPRDeferredLightVS::GetParameters(View);

	TShaderMapRef<FNPRSkyLightPS> PixelShader(View.ShaderMap, PermutationVector);

	GraphBuilder.AddPass(
		RDG_EVENT_NAME("NPRSkyLight"),
		PassParameters,
		ERDGPassFlags::Raster,
		[&View, PixelShader, PassParameters, bDepthBounds](FRDGAsyncTask, FRHICommandList& RHICmdList)
	{
		FGraphicsPipelineStateInitializer GraphicsPSOInit;
		RHICmdList.ApplyCachedRenderTargets(GraphicsPSOInit);
		SetupNPRFullscreenAdditivePSOState(bDepthBounds, GraphicsPSOInit);

		FNPRDeferredLightVS::FPermutationDomain PermutationVectorVS;
		PermutationVectorVS.Set<FNPRDeferredLightVS::FRadialLight>(false);
		TShaderMapRef<FNPRDeferredLightVS> VertexShader(View.ShaderMap, PermutationVectorVS);

		GraphicsPSOInit.BoundShaderState.VertexShaderRHI = VertexShader.GetVertexShader();
		GraphicsPSOInit.BoundShaderState.PixelShaderRHI = PixelShader.GetPixelShader();
		ValidateNPRPSOPrecacheState(GraphicsPSOInit);

		SetGraphicsPipelineState(RHICmdList, GraphicsPSOInit, 0);
		SetDepthBoundsExcludingSky(RHICmdList, GraphicsPSOInit);

		RHICmdList.SetViewport(View.ViewRect.Min.X, View.ViewRect.Min.Y, 0.0f, View.ViewRect.Max.X, View.ViewRect.Max.Y, 1.0f);

		SetShaderParameters(RHICmdList, VertexShader, VertexShader.GetVertexShader(), PassParameters->VS);
		SetShaderParameters(RHICmdList, PixelShader, PixelShader.GetPixelShader(), PassParameters->PS);

		DrawRectangle(
			RHICmdList,
			0, 0,
			View.ViewRect.Width(), View.ViewRect.Height(),
			View.ViewRect.Min.X, View.ViewRect.Min.Y,
			View.ViewRect.Width(), View.ViewRect.Height(),
			FIntPoint(View.ViewRect.Width(), View.ViewRect.Height()),
			View.GetSceneTexturesConfig().Extent,
			VertexShader,
			EDRF_UseTriangleOptimization);
	});
}

} // namespace NPRLightRendering

//=============================================================================
// PSO precaching, as the engine's DeferredLightGlobalPSOCollector: the light pass permutations the current
// configuration renders with (ShouldPrecachePermutation) in every pipeline state the pass draws them with,
// plus the shadow color pass and the sky pass permutations the configuration renders with. States come from the
// setup functions the passes use.
//=============================================================================

void NPRLightGlobalPSOCollector(
	const FSceneTexturesConfig& SceneTexturesConfig,
	int32 GlobalPSOCollectorIndex,
	TArray<FPSOPrecacheData>& PSOInitializers)
{
	const EShaderPlatform ShaderPlatform = SceneTexturesConfig.ShaderPlatform;
	if (!IsFeatureLevelSupported(ShaderPlatform, ERHIFeatureLevel::SM5))
	{
		return;
	}

	FGlobalShaderMap* GlobalShaderMap = GetGlobalShaderMap(ShaderPlatform);
	if (!GlobalShaderMap)
	{
		return;
	}

	auto AddPSOInitializer = [&](FGraphicsPipelineStateInitializer& GraphicsPSOInit, const FGraphicsPipelineRenderTargetsInfo& RenderTargetsInfo)
	{
		GraphicsPSOInit.StatePrecachePSOHash = RHIComputeStatePrecachePSOHash(GraphicsPSOInit);
		ApplyTargetsInfo(GraphicsPSOInit, RenderTargetsInfo);

		FPSOPrecacheData PSOPrecacheData;
		PSOPrecacheData.bRequired = true;
		PSOPrecacheData.Priority = EPSOPrecachePriority::High;
		PSOPrecacheData.Type = FPSOPrecacheData::EType::Graphics;
		PSOPrecacheData.GraphicsPSOInitializer = GraphicsPSOInit;
#if PSO_PRECACHING_VALIDATE
		PSOPrecacheData.PSOCollectorIndex = GlobalPSOCollectorIndex;
		PSOPrecacheData.VertexFactoryType = nullptr;
#endif
		PSOInitializers.Add(MoveTemp(PSOPrecacheData));
	};

	// SceneColor, as the engine's light passes bind it
	FGraphicsPipelineRenderTargetsInfo SceneColorTargetsInfo;
	SceneColorTargetsInfo.NumSamples = 1;
	AddRenderTargetInfo(SceneTexturesConfig.ColorFormat, SceneTexturesConfig.ColorCreateFlags, SceneColorTargetsInfo);

	// Light passes add the shadow mask and read scene depth (RenderNPRLight)
	FGraphicsPipelineRenderTargetsInfo LightTargetsInfo = SceneColorTargetsInfo;
	const FRDGTextureDesc ShadowMaskDesc = NPRLightRendering::GetShadowMaskDesc(FIntPoint(1, 1));
	AddRenderTargetInfo(ShadowMaskDesc.Format, ShadowMaskDesc.Flags, LightTargetsInfo);
	SetupDepthStencilInfo(PF_DepthStencil, SceneTexturesConfig.DepthCreateFlags, ERenderTargetLoadAction::ELoad,
		ERenderTargetLoadAction::ELoad, FExclusiveDepthStencil::DepthRead_StencilWrite, LightTargetsInfo);

	// The pixel shader of a permutation the current configuration renders with. As the engine collector, a pixel
	// shader whose code is not loaded is skipped rather than loaded here.
	auto GetPrecachedPixelShader = [GlobalShaderMap, ShaderPlatform](FGlobalShaderType& ShaderType, int32 PermutationId) -> FRHIPixelShader*
	{
		const bool bRequired = false;
		const EShaderPermutationFlags PermutationFlags = EShaderPermutationFlags::None;
		if (!ShaderType.ShouldCompilePermutation(ShaderPlatform, PermutationId, PermutationFlags)
			|| ShaderType.ShouldPrecachePermutation(ShaderPlatform, PermutationId, PermutationFlags) != EShaderPermutationPrecacheRequest::Precached)
		{
			return nullptr;
		}

		const TShaderRef<FShader> PixelShader = GlobalShaderMap->GetShader(&ShaderType, PermutationId);
		return PixelShader.IsValid() ? static_cast<FRHIPixelShader*>(PixelShader.GetRHIShaderBase(SF_Pixel, bRequired)) : nullptr;
	};

	FGlobalShaderType& LightShaderType = FNPRDeferredLightPS::GetStaticType();
	for (int32 PermutationId = 0; PermutationId < LightShaderType.GetPermutationCount(); PermutationId++)
	{
		FRHIPixelShader* PixelShaderRHI = GetPrecachedPixelShader(LightShaderType, PermutationId);
		if (!PixelShaderRHI)
		{
			continue;
		}

		const FNPRDeferredLightPS::FPermutationDomain PermutationVector(PermutationId);
		const bool bIsDirectional = PermutationVector.Get<FNPRDeferredLightPS::FSourceShapeDim>() == ENPRLightSourceShape::Directional;

		FNPRDeferredLightVS::FPermutationDomain PermutationVectorVS;
		PermutationVectorVS.Set<FNPRDeferredLightVS::FRadialLight>(!bIsDirectional);
		TShaderMapRef<FNPRDeferredLightVS> VertexShader(GlobalShaderMap, PermutationVectorVS);

		// Radial lights: camera inside or outside the bounding geometry, each with and without reversed
		// culling. The directional pass draws without culling or depth test: one state.
		const int32 NumStates = bIsDirectional ? 1 : 4;
		for (int32 StateIndex = 0; StateIndex < NumStates; StateIndex++)
		{
			const bool bCameraInsideLightGeometry = (StateIndex & 1) != 0;
			const bool bReverseCulling = (StateIndex & 2) != 0;

			FGraphicsPipelineStateInitializer GraphicsPSOInit;
			SetupNPRLightGraphicsPSOState(bIsDirectional, bCameraInsideLightGeometry, bReverseCulling, GraphicsPSOInit);
			GraphicsPSOInit.BoundShaderState.VertexShaderRHI = VertexShader.GetVertexShader();
			GraphicsPSOInit.BoundShaderState.PixelShaderRHI = PixelShaderRHI;
			AddPSOInitializer(GraphicsPSOInit, LightTargetsInfo);
		}
	}

	// Shadow color and sky passes: fullscreen, SceneColor, and scene depth with the depth bounds test (BindDepthForDepthBounds)
	const bool bFullscreenDepthBounds = NPRLightRenderingUtils::UseDepthBoundsTest();
	FGraphicsPipelineRenderTargetsInfo FullscreenTargetsInfo = SceneColorTargetsInfo;
	if (bFullscreenDepthBounds)
	{
		SetupDepthStencilInfo(PF_DepthStencil, SceneTexturesConfig.DepthCreateFlags, ERenderTargetLoadAction::ELoad,
			ERenderTargetLoadAction::ELoad, FExclusiveDepthStencil::DepthRead_StencilRead, FullscreenTargetsInfo);
	}
	FNPRDeferredLightVS::FPermutationDomain FullscreenPermutationVectorVS;
	FullscreenPermutationVectorVS.Set<FNPRDeferredLightVS::FRadialLight>(false);
	TShaderMapRef<FNPRDeferredLightVS> FullscreenVertexShader(GlobalShaderMap, FullscreenPermutationVectorVS);

	auto AddFullscreenAdditivePSO = [&](FRHIPixelShader* PixelShaderRHI)
	{
		FGraphicsPipelineStateInitializer GraphicsPSOInit;
		SetupNPRFullscreenAdditivePSOState(bFullscreenDepthBounds, GraphicsPSOInit);
		GraphicsPSOInit.BoundShaderState.VertexShaderRHI = FullscreenVertexShader.GetVertexShader();
		GraphicsPSOInit.BoundShaderState.PixelShaderRHI = PixelShaderRHI;
		AddPSOInitializer(GraphicsPSOInit, FullscreenTargetsInfo);
	};
	AddFullscreenAdditivePSO(TShaderMapRef<FNPRDeferredShadowPS>(GlobalShaderMap).GetPixelShader());

	FGlobalShaderType& SkyShaderType = FNPRSkyLightPS::GetStaticType();
	for (int32 PermutationId = 0; PermutationId < SkyShaderType.GetPermutationCount(); PermutationId++)
	{
		if (FRHIPixelShader* PixelShaderRHI = GetPrecachedPixelShader(SkyShaderType, PermutationId))
		{
			AddFullscreenAdditivePSO(PixelShaderRHI);
		}
	}
}

FRegisterGlobalPSOCollectorFunction RegisterNPRLightPSOCollector(
	&NPRLightGlobalPSOCollector,
	NPRLightPSOCollectorName);
