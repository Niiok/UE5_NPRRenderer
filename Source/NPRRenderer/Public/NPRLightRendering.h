// NPR Light Rendering
// Based on Engine's LightRendering.cpp - provides identical per-light rendering with NPR BRDF
// Uses DeferredLightUniformWrapper to avoid linker errors

#pragma once

#include "CoreMinimal.h"
#include "GlobalShader.h"
#include "ShaderParameterStruct.h"
#include "ShaderParameterMacros.h"
#include "RenderGraph.h"
#include "SceneRendering.h"
#include "ShadowRendering.h"  // For FProjectedShadowInfo
#include "SceneTextureParameters.h"
#include "HZB.h"

#include "DeferredLightUniformWrapper.h"
#include "ForwardLightUniformWrapper.h"
#include "ReflectionUniformWrapper.h"
#include "ReflectionCaptureWrapper.h"
#include "NPRLightRenderingUtils.h"

class FLightSceneInfo;

//=============================================================================
// Light Source Shape Enum (matching engine's LightRendering.cpp)
//=============================================================================

enum class ENPRLightSourceShape : uint8
{
	Directional = 0,
	Capsule = 1,  // Point/Spot lights
	Rect = 2,
	MAX
};

//=============================================================================
// Shadow Type Enum — compile-time permutation replaces runtime bUsePointLightShadow
// Mutually exclusive: Point params and CSM params never coexist in GPU cbuffer
//=============================================================================

enum class ENPRShadowType : uint8
{
	None = 0,         // No shadow
	PointCubemap = 1, // One-pass cubemap PCF (ShadowDepthCubeTexture): point and rect lights
	Shadow2D = 2,     // 2D ManualPCF — Spot (single matrix) or Directional (CSM cascades)
	MAX
};

//=============================================================================
// FNPRDeferredLightPS - NPR version of FDeferredLightPS
// Same parameter structure, different BRDF
// Uses FDeferredLightUniformWrapper (identical layout to engine's FDeferredLightUniformStruct)
//=============================================================================

class FNPRDeferredLightPS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FNPRDeferredLightPS);
	SHADER_USE_PARAMETER_STRUCT(FNPRDeferredLightPS, FGlobalShader);

	// Permutation dimensions
	class FSourceShapeDim : SHADER_PERMUTATION_ENUM_CLASS("LIGHT_SOURCE_SHAPE", ENPRLightSourceShape);
	class FSourceTextureDim : SHADER_PERMUTATION_BOOL("USE_SOURCE_TEXTURE");
	class FLightingChannelsDim : SHADER_PERMUTATION_BOOL("USE_LIGHTING_CHANNELS");
	// Shadow quality permutation: 1=NoFiltering, 2=1x1 PCF, 3=3x3 PCF, 4=5x5 PCF
	class FShadowQualityDim : SHADER_PERMUTATION_RANGE_INT("SHADOW_QUALITY", 1, 4);
	// Shadow type permutation: None/PointCubemap/Shadow2D — replaces runtime bUsePointLightShadow
	class FShadowTypeDim : SHADER_PERMUTATION_ENUM_CLASS("NPR_SHADOW_TYPE", ENPRShadowType);

	using FPermutationDomain = TShaderPermutationDomain<
		FSourceShapeDim,
		FSourceTextureDim,
		FLightingChannelsDim,
		FShadowQualityDim,
		FShadowTypeDim
	>;

	// Shader parameters - uses FDeferredLightUniformWrapper (binds as "DeferredLightUniforms" in shader)
	// Order matches engine expectations - additional parameters at the end
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTextures)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FDeferredLightUniformWrapper, DeferredLightUniforms)
		
		// Lighting channels texture
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<uint>, LightingChannelsTexture)
		
		// IES Profile (currently unused - USE_IES_PROFILE=0)
		// SHADER_PARAMETER_TEXTURE(Texture2D, IESTexture)
		// SHADER_PARAMETER_SAMPLER(SamplerState, IESSampler)
		
		// === Additional parameters below (shadow + NPR) ===
		// Active parameters depend on NPR_SHADOW_TYPE permutation:
		//   NPR_SHADOW_TYPE=0 (None):         no shadow params bound
		//   NPR_SHADOW_TYPE=1 (PointCubemap):  ShadowDepthCubeTexture, ShadowViewProjectionMatrices, PointLightDepthBias
		//   NPR_SHADOW_TYPE=2 (Shadow2D):      ShadowDepthTexture, CSM* params
		// Unused params are stripped by shader compiler → no GPU cbuffer waste
		
		// Point light cubemap shadow (NPR_SHADOW_TYPE == 1 only)
		SHADER_PARAMETER_RDG_TEXTURE(TextureCube, ShadowDepthCubeTexture)
		SHADER_PARAMETER_SAMPLER(SamplerComparisonState, ShadowDepthCubeTextureSampler)
		SHADER_PARAMETER_ARRAY(FMatrix44f, ShadowViewProjectionMatrices, [6])
		SHADER_PARAMETER(float, InvShadowmapResolution)
		// .x:DepthBias, .y:SlopeDepthBias, .z:MaxSlopeDepthBias
		SHADER_PARAMETER(FVector3f, PointLightDepthBias)
		
		// 2D shadow map: directional CSM (up to 4 cascades) or spot light (cascade 0 only).
		// Laid out like the engine's forward CSM data (FForwardDirectionalLightShadowMapParameters): per-cascade
		// arrays the shader indexes by cascade, read straight from the constant buffer.
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, ShadowDepthTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, ShadowDepthTextureSampler)
		// xy = shadow atlas resolution, zw = 1 / resolution
		SHADER_PARAMETER(FVector4f, ShadowBufferSize)
		// Number of valid cascades (spot: 1)
		SHADER_PARAMETER(uint32, NumCSMCascades)
		// View depth at which each cascade ends (SplitFar); unused cascades FLT_MAX
		SHADER_PARAMETER(FVector4f, CSMCascadeEndDepth)
		// Translated world -> shadow atlas UV and normalized depth, as the engine's forward CSM
		SHADER_PARAMETER_ARRAY(FMatrix44f, CSMTranslatedWorldToShadow, [4])
		// x: 1 / soft transition size (PCF), y: world size of one texel x r.NPR.Shadow.NormalOffsetScale,
		// z: fade plane offset, w: 1 / fade plane length (0 = no fade into the next cascade)
		SHADER_PARAMETER_ARRAY(FVector4f, CSMCascadeParams, [4])
		// CSM receiver normal offset (see GetCSMNormalOffsetInTexels in NPRShadowUtils.ush).
		// xyz: shadow-map u axis in world space, w: engine depth bias in texels
		SHADER_PARAMETER(FVector4f, CSMNormalOffsetAxisU)
		// xyz: shadow-map v axis in world space, w: engine slope bias in texels
		SHADER_PARAMETER(FVector4f, CSMNormalOffsetAxisV)
		// Engine slope bias clamp (r.Shadow.ShadowMaxSlopeScaleDepthBias)
		SHADER_PARAMETER(float, CSMNormalOffsetMaxSlope)
		// Engine receiver bias (GetShaderReceiverDepthBias): the PCF transition scale is multiplied by
		// lerp(CSMReceiverBias, 1, NoL), as the engine's deferred shadow projection does
		SHADER_PARAMETER(float, CSMReceiverBias)
		
		// Shadow post-processing parameters (same as engine's ShadowProjectionPixelShader.usf)
		// ShadowSharpen: Controls shadow edge sharpness (r.Shadow.Sharpen CVar, default 1.0)
		SHADER_PARAMETER(float, ShadowSharpen)
		// ShadowFadeFraction: Shadow fade multiplier (default 1.0, from FProjectedShadowInfo)
		SHADER_PARAMETER(float, ShadowFadeFraction)
		
		// NPR params are derived from GBuffer in the shader (no CVars): Metallic->shadow threshold,
		// Specular->highlight threshold, Roughness->shadow softness/highlight size, BaseColor->diffuse.

		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);

		// Permutations RemapPermutation folds into another one are never requested
		if (RemapPermutation(PermutationVector) != PermutationVector)
		{
			return false;
		}

		// Whole-scene shadows: directional lights use CSM, spot lights a 2D shadow map, point and rect lights a
		// one-pass cubemap (the light proxies' bOnePassPointLightShadow)
		switch (PermutationVector.Get<FShadowTypeDim>())
		{
		case ENPRShadowType::PointCubemap:
			if (PermutationVector.Get<FSourceShapeDim>() == ENPRLightSourceShape::Directional)
			{
				return false;
			}
			break;
		case ENPRShadowType::Shadow2D:
			if (PermutationVector.Get<FSourceShapeDim>() == ENPRLightSourceShape::Rect)
			{
				return false;
			}
			break;
		default:
			break;
		}

		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}

	// Precached: the permutations the current configuration renders with. Lighting channels and the other
	// shadow qualities compile when first used (NotPrecached keeps them valid at runtime).
	static EShaderPermutationPrecacheRequest ShouldPrecachePermutation(const FGlobalShaderPermutationParameters& Parameters);

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		
		// Required defines (matching engine's DeferredLightPixelShaders.usf)
		OutEnvironment.SetDefine(TEXT("SUPPORT_CONTACT_SHADOWS"), 0);
		OutEnvironment.SetDefine(TEXT("NON_DIRECTIONAL_DIRECT_LIGHTING"), 0);
		OutEnvironment.SetDefine(TEXT("USE_HAIR_LIGHTING"), 0);
		OutEnvironment.SetDefine(TEXT("USE_ATMOSPHERE_TRANSMITTANCE"), 0);
		OutEnvironment.SetDefine(TEXT("USE_CLOUD_TRANSMITTANCE"), 0);
		OutEnvironment.SetDefine(TEXT("USE_VIRTUAL_SHADOW_MAP_MASK"), 0);
		OutEnvironment.SetDefine(TEXT("USE_ADAPTIVE_VOLUMETRIC_SHADOW_MAP"), 0);
		OutEnvironment.SetDefine(TEXT("SHADING_PATH_DEFERRED"), 1);
		OutEnvironment.SetDefine(TEXT("ALLOW_STATIC_LIGHTING"), 1);
		
		// Features not yet implemented in NPR — hardcoded off (no permutation dimension)
		OutEnvironment.SetDefine(TEXT("USE_IES_PROFILE"), 0);
		OutEnvironment.SetDefine(TEXT("USE_TRANSMISSION"), 0);
		
		// Note: LIGHT_SOURCE_SHAPE, USE_SOURCE_TEXTURE, USE_LIGHTING_CHANNELS,
		//       SHADOW_QUALITY, NPR_SHADOW_TYPE are set by permutation dimensions
		
		// Engine cascade fade regions (NPRLightRenderingUtils.h); the C++ side fills the fade params
		OutEnvironment.SetDefine(TEXT("NPR_CSM_BLEND_CASCADES"), NPR_CSM_BLEND_CASCADES);
	}

	static FPermutationDomain RemapPermutation(FPermutationDomain PermutationVector)
	{
		// Source texture only valid for Rect lights (engine identical)
		if (PermutationVector.Get<FSourceShapeDim>() != ENPRLightSourceShape::Rect)
		{
			PermutationVector.Set<FSourceTextureDim>(false);
		}

		// No shadow: SHADOW_QUALITY is unused
		if (PermutationVector.Get<FShadowTypeDim>() == ENPRShadowType::None)
		{
			PermutationVector.Set<FShadowQualityDim>(1);
		}

		return PermutationVector;
	}
	
	// Override job priority to match engine's FDeferredLightPS behavior
	// Deferred light shaders can be slow to compile, so prioritize them
	static EShaderCompileJobPriority GetOverrideJobPriority()
	{
		return EShaderCompileJobPriority::ExtraHigh;
	}
};

//=============================================================================
// Render Parameters Structure - Uses our replicated vertex shader parameters
//=============================================================================

BEGIN_SHADER_PARAMETER_STRUCT(FNPRRenderLightParameters, )
	SHADER_PARAMETER_STRUCT_INCLUDE(FNPRDeferredLightVS::FParameters, VS)
	SHADER_PARAMETER_STRUCT_INCLUDE(FNPRDeferredLightPS::FParameters, PS)
END_SHADER_PARAMETER_STRUCT()

//=============================================================================
// FNPRDeferredShadowPS - Applies NPR shadow color from GBuffer.CustomData.rgb
// Engine's SkyLight pass handles actual sky lighting.
// This pass only adds shadow color based on accumulated ShadowMask.
//=============================================================================

class FNPRDeferredShadowPS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FNPRDeferredShadowPS);
	SHADER_USE_PARAMETER_STRUCT(FNPRDeferredShadowPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTextures)
		
		// Shadow mask texture (accumulated from light passes with Max blend)
		// 0 = fully in shadow (no lights), 1 = fully lit (any light illuminates)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, ShadowMaskTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, ShadowMaskSampler)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}
};

// Pass parameters for NPR Deferred Shadow (VS + PS combined)
BEGIN_SHADER_PARAMETER_STRUCT(FNPRDeferredShadowPassParameters, )
	SHADER_PARAMETER_STRUCT_INCLUDE(FNPRDeferredLightVS::FParameters, VS)
	SHADER_PARAMETER_STRUCT_INCLUDE(FNPRDeferredShadowPS::FParameters, PS)
END_SHADER_PARAMETER_STRUCT()

//=============================================================================
// FNPRSkyLightPS - NPR-dedicated sky light + reflection
// Self-sources sky data (SH irradiance + convolved cubemap) from the SkyLight proxy
// since the engine's SkyLighting show flag is off (engine GPU sky data is zeroed).
// Diffuse: NPR toon ambient (NPRSkyDiffuse). Specular: the engine's reflection environment (SSR, captures, sky).
//=============================================================================

class FNPRSkyLightPS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FNPRSkyLightPS);
	SHADER_USE_PARAMETER_STRUCT(FNPRSkyLightPS, FGlobalShader);

	// SSR trace of the view's engine SSR quality (the engine's SSR_QUALITY): 0 = no SSR, 1..4 = ESSRQuality
	// Low..Epic
	class FSSRQualityDim : SHADER_PERMUTATION_RANGE_INT("NPR_SSR_QUALITY", 0, 5);
	using FPermutationDomain = TShaderPermutationDomain<FSSRQualityDim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTextures)

		// Sky data: real-time capture (Scene GPU targets) or baked (SkyLight proxy).
		// SH coefficients packed identically to View.SkyIrradianceEnvironmentMap (8 x float4).
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, NPRSkyIrradiance)
		SHADER_PARAMETER(FVector3f, NPRSkyColor)
		SHADER_PARAMETER(float, NPRSkyMaxMip)
		SHADER_PARAMETER_RDG_TEXTURE(TextureCube, NPRSkyCubemap)
		SHADER_PARAMETER_SAMPLER(SamplerState, NPRSkyCubemapSampler)

		// The engine SSR pass's inputs (FSSRCommonParameters + FSSRPassCommonParameters in ScreenSpaceRayTracing.cpp)
		SHADER_PARAMETER(FVector4f, SSRParams)
		SHADER_PARAMETER_STRUCT_INCLUDE(FSceneTextureParameters, SSRSceneTextures)
		SHADER_PARAMETER(FVector4f, PrevScreenPositionScaleBias)
		SHADER_PARAMETER(float, PrevSceneColorPreExposureCorrection)
		SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture2D, SceneColor)
		SHADER_PARAMETER_SAMPLER(SamplerState, SceneColorSampler)
		SHADER_PARAMETER_STRUCT_INCLUDE(FHZBParameters, HZBParameters)

		// The engine's EnvBRDF lookup table (BRDF.ush)
		SHADER_PARAMETER_TEXTURE(Texture2D, PreIntegratedGF)
		SHADER_PARAMETER_SAMPLER(SamplerState, PreIntegratedGFSampler)

		// Reflection environment (captures + sky). Bound via wrappers since the engine UB metadata
		// isn't RENDERER_API-exported. ForwardLightStruct carries the per-tile reflection-capture
		// culling grid; ReflectionStruct the cubemap array + sky cubemap; ReflectionCaptureSM5 the
		// per-capture transforms. Consumed by CompositeReflectionCapturesAndSkylightTWS in the shader.
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FForwardLightUniformWrapper, ForwardLightStruct)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FReflectionUniformWrapper, ReflectionStruct)
		SHADER_PARAMETER_STRUCT_REF(FReflectionCaptureWrapper, ReflectionCaptureSM5)

		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}

	// Precached: no SSR and the SSR qualities r.SSR.Quality allows (the post-process SSR quality can lower it per
	// view). Higher qualities compile their pipeline state when first used.
	static EShaderPermutationPrecacheRequest ShouldPrecachePermutation(const FGlobalShaderPermutationParameters& Parameters);

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		// CompositeReflectionCapturesAndSkylightTWS: blended per-tile capture grid, box + sphere shapes.
		OutEnvironment.SetDefine(TEXT("REFLECTION_COMPOSITE_USE_BLENDED_REFLECTION_CAPTURES"), 1);
		OutEnvironment.SetDefine(TEXT("REFLECTION_COMPOSITE_HAS_BOX_CAPTURES"), 1);
		OutEnvironment.SetDefine(TEXT("REFLECTION_COMPOSITE_HAS_SPHERE_CAPTURES"), 1);
		// Forward light grid layout (engine values from FForwardLightingParameters). Required: without it
		// NUM_CULLED_LIGHTS_GRID_STRIDE defaults to 0 and the capture grid offset math collapses to 0 counts.
		OutEnvironment.SetDefine(TEXT("NUM_CULLED_LIGHTS_GRID_STRIDE"), 2);
		OutEnvironment.SetDefine(TEXT("NUM_CULLED_GRID_PRIMITIVE_TYPES"), 2);
		// Sky reflection block is gated by ENABLE_SKY_LIGHT; without it the sky fallback compiles out.
		OutEnvironment.SetDefine(TEXT("ENABLE_SKY_LIGHT"), 1);
		// Static-lighting path on (engine default): enables ComputeMixingWeight, which normalizes capture
		// reflections to GBuffer.IndirectIrradiance (the precomputed indirect from the lightmap/ILC). This is
		// what keeps metal lit without a sky light. The shader passes the real IndirectIrradiance (not 0).
		OutEnvironment.SetDefine(TEXT("ALLOW_STATIC_LIGHTING"), 1);
		// As the engine's SSR and reflection passes: the trace and the reflection bend by the GBuffer anisotropy
		OutEnvironment.SetDefine(TEXT("SUPPORTS_ANISOTROPIC_MATERIALS"), FDataDrivenShaderPlatformInfo::GetSupportsAnisotropicMaterials(Parameters.Platform));
	}
};

// Pass parameters for NPR Sky Light (VS + PS combined)
BEGIN_SHADER_PARAMETER_STRUCT(FNPRSkyLightPassParameters, )
	SHADER_PARAMETER_STRUCT_INCLUDE(FNPRDeferredLightVS::FParameters, VS)
	SHADER_PARAMETER_STRUCT_INCLUDE(FNPRSkyLightPS::FParameters, PS)
END_SHADER_PARAMETER_STRUCT()

//=============================================================================
// Helper Functions for NPR Light Rendering
//=============================================================================

namespace NPRLightRendering
{
	// Shadow mask: light passes write it (max blend), the shadow color pass reads it
	FRDGTextureDesc GetShadowMaskDesc(FIntPoint Extent);

	// Lighting channels per pixel, copied from the scene stencil as the engine's
	// CopyStencilToLightingChannelTexture. Nanite pixels have no channel bits in stencil and read as the default
	// channel (the engine takes theirs from the Nanite shading mask, which the base pass hook cannot reach).
	// Null when the view has no primitive outside the default channel.
	FRDGTextureRef CopyStencilToLightingChannelTexture(
		FRDGBuilder& GraphBuilder,
		const FViewInfo& View,
		FRDGTextureRef SceneDepthTexture);

	// Render a single light using NPR BRDF
	// Outputs to SceneColor (additive) and ShadowMaskTexture (max blend)
	// LightingChannelsTexture: from CopyStencilToLightingChannelTexture (may be null)
	void RenderNPRLight(
		FRDGBuilder& GraphBuilder,
		const FScene* Scene,
		const FViewInfo& View,
		const FMinimalSceneTextures& SceneTextures,
		const FLightSceneInfo* LightSceneInfo,
		FRDGTextureRef LightingChannelsTexture,
		FRDGTextureRef ShadowMaskTexture);
	
	// Apply shadow tint from GBuffer.CustomData.rgb
	// Reads ShadowMaskTexture and adds tint color to shadowed areas
	void RenderNPRShadow(
		FRDGBuilder& GraphBuilder,
		const FViewInfo& View,
		const FMinimalSceneTextures& SceneTextures,
		FRDGTextureRef ShadowMaskTexture);

	// NPR sky light + reflection (ambient diffuse + metallic capture/sky/SSR reflection), additive to
	// SceneColor. Always runs (captures/SSR are sky-light independent); the SKY terms are gated by:
	//   bSkyLightingEnabled    - incoming SkyLighting flag -> sky cubemap (specular + diffuse source)
	//   bDiffuseAmbientEnabled - incoming GlobalIllumination flag -> sky SH diffuse ambient (indirect)
	void RenderNPRSkyLight(
		FRDGBuilder& GraphBuilder,
		const FScene* Scene,
		const FViewInfo& View,
		const FMinimalSceneTextures& SceneTextures,
		bool bSkyLightingEnabled,
		bool bDiffuseAmbientEnabled);
}
