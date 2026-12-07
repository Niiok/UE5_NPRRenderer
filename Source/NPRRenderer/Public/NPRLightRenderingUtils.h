// NPR Light Rendering Utilities
// Replicates engine functions that are not exported with RENDERER_API

#pragma once

#include "CoreMinimal.h"
#include "RHI.h"
#include "RHIResources.h"
#include "RenderResource.h"
#include "GlobalShader.h"
#include "ShaderParameterStruct.h"
#include "SceneRendering.h"
#include "LightSceneInfo.h"
#include "ShadowRendering.h"  // For FProjectedShadowInfo
#include "ScreenSpaceRayTracing.h"  // For ESSRQuality
#include "VolumetricCloudRendering.h"  // For FLightCloudTransmittanceParameters

//=============================================================================
// NPR_CSM_BLEND_CASCADES: the engine's cascade fade regions (FShadowCascadeSettings::FadePlane*):
// blend into the next cascade, and fade out to unshadowed at the end of the last one.
// A second PCF lookup only in blend regions. 1 = engine behaviour (default), 0 = hard cascade seams
//=============================================================================
#ifndef NPR_CSM_BLEND_CASCADES
#define NPR_CSM_BLEND_CASCADES 1
#endif

//=============================================================================
// NPR Stenciling Geometry - Replicates engine's StencilingGeometry
//=============================================================================

namespace NPRStencilingGeometry
{
	// Sphere vertex buffer (18 sides, 12 rings) - same as engine
	class FNPRStencilSphereVertexBuffer : public FVertexBuffer
	{
	public:
		static const int32 NumSides = 18;
		static const int32 NumRings = 12;
		
		int32 GetNumRings() const { return NumRings; }
		int32 GetVertexCount() const { return NumSphereVerts; }
		
		void InitRHI(FRHICommandListBase& RHICmdList) override;
		
		void CalcTransform(FVector4f& OutPosAndScale, const FSphere& Sphere, const FVector& PreViewTranslation, bool bConservativelyBoundSphere = true);
		
	private:
		int32 NumSphereVerts = 0;
	};
	
	// Sphere index buffer
	class FNPRStencilSphereIndexBuffer : public FIndexBuffer
	{
	public:
		static const int32 NumSides = 18;
		static const int32 NumRings = 12;
		
		int32 GetIndexCount() const { return NumIndices; }
		
		void InitRHI(FRHICommandListBase& RHICmdList) override;
		
	private:
		int32 NumIndices = 0;
	};
	
	// Cone for spot lights — matches engine's FStencilConeIndexBuffer/FStencilConeVertexBuffer
	// Vertex positions are all zero; actual geometry is generated procedurally in the vertex shader
	class FNPRStencilConeIndexBuffer : public FIndexBuffer
	{
	public:
		static const int32 NumSides = 18;
		static const int32 NumSlices = 12;
		// Cone body (NumSides * NumSlices) + Spherical cap (NumSides * NumSlices)
		static const uint32 NumVerts = NumSides * NumSlices * 2;
		
		int32 GetIndexCount() const { return NumIndices; }
		
		void InitRHI(FRHICommandListBase& RHICmdList) override;
		
	private:
		int32 NumIndices = 0;
	};
	
	class FNPRStencilConeVertexBuffer : public FVertexBuffer
	{
	public:
		static const int32 NumVerts = FNPRStencilConeIndexBuffer::NumSides * FNPRStencilConeIndexBuffer::NumSlices * 2;
		
		void InitRHI(FRHICommandListBase& RHICmdList) override;
	};
	
	// Global resource instances
	extern TGlobalResource<FNPRStencilSphereVertexBuffer> GNPRStencilSphereVertexBuffer;
	extern TGlobalResource<FNPRStencilSphereIndexBuffer> GNPRStencilSphereIndexBuffer;
	extern TGlobalResource<FNPRStencilConeVertexBuffer> GNPRStencilConeVertexBuffer;
	extern TGlobalResource<FNPRStencilConeIndexBuffer> GNPRStencilConeIndexBuffer;
	
	// Draw functions
	void DrawSphere(FRHICommandList& RHICmdList);
	void DrawCone(FRHICommandList& RHICmdList);
}

//=============================================================================
// NPR Stenciling Geometry Shader Parameters
//=============================================================================

BEGIN_SHADER_PARAMETER_STRUCT(FNPRStencilingGeometryParameters, )
	SHADER_PARAMETER(FVector4f, StencilingGeometryPosAndScale)
	SHADER_PARAMETER(FVector4f, StencilingConeParameters)
	SHADER_PARAMETER(FMatrix44f, StencilingConeTransform)
END_SHADER_PARAMETER_STRUCT()

namespace NPRLightRenderingUtils
{
	// Get stenciling parameters for a light
	FNPRStencilingGeometryParameters GetStencilingGeometryParameters(const FVector4f& InStencilingGeometryPosAndScale);
	FNPRStencilingGeometryParameters GetStencilingGeometryParameters(const FSceneView& View, const FLightSceneInfo* LightSceneInfo);
}

//=============================================================================
// NPR Fullscreen Rectangle Parameters - Replicates FDrawFullScreenRectangleParameters
//=============================================================================

BEGIN_SHADER_PARAMETER_STRUCT(FNPRDrawFullScreenRectangleParameters, )
	SHADER_PARAMETER(FVector4f, PosScaleBias)
	SHADER_PARAMETER(FVector4f, UVScaleBias)
	SHADER_PARAMETER(FVector4f, InvTargetSizeAndTextureSize)
END_SHADER_PARAMETER_STRUCT()

namespace NPRLightRenderingUtils
{
	FNPRDrawFullScreenRectangleParameters GetFullScreenRectParameters(
		float X, float Y,
		float SizeX, float SizeY,
		float U, float V,
		float SizeU, float SizeV,
		FIntPoint TargetSize,
		FIntPoint TextureSize);
}

//=============================================================================
// NPR Deferred Light Vertex Shader - Replicates FDeferredLightVS
//=============================================================================

class FNPRDeferredLightVS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FNPRDeferredLightVS);
	SHADER_USE_PARAMETER_STRUCT(FNPRDeferredLightVS, FGlobalShader);
	
	class FRadialLight : SHADER_PERMUTATION_BOOL("SHADER_RADIAL_LIGHT");
	using FPermutationDomain = TShaderPermutationDomain<FRadialLight>;
	
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_STRUCT_INCLUDE(FNPRDrawFullScreenRectangleParameters, FullScreenRect)
		SHADER_PARAMETER_STRUCT_INCLUDE(FNPRStencilingGeometryParameters, Geometry)
	END_SHADER_PARAMETER_STRUCT()
	
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters);
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment);
	
	// Replicated GetParameters functions
	static FParameters GetParameters(const FViewInfo& View, bool bBindViewUniform = true);
	static FParameters GetParameters(const FViewInfo& View, const FLightSceneInfo* LightSceneInfo, bool bBindViewUniform = true);
	static FParameters GetParameters(const FViewInfo& View,
		float X, float Y,
		float SizeX, float SizeY,
		float U, float V,
		float SizeU, float SizeV,
		FIntPoint TargetSize,
		FIntPoint TextureSize,
		bool bBindViewUniform = true);
};

//=============================================================================
// NPR Light Visibility Helper - Replicates FLightSceneInfo::ShouldRenderLight
//=============================================================================

namespace NPRLightRenderingUtils
{
	bool ShouldRenderLight(const FLightSceneInfo* LightSceneInfo, const FViewInfo& View, bool bOffscreen = false);

	// Depth bounds test for the NPR passes, as the engine's SetupLightGraphicsPSOState
	// (GSupportsDepthBoundsTest && r.AllowDepthBoundsTest)
	bool UseDepthBoundsTest();

	// Replicate CalculateLightNearFarDepthFromBounds (static in LightRendering.cpp): device depth range of
	// the light's bounding sphere along the view direction
	void CalculateLightNearFarDepthFromBounds(const FViewInfo& View, const FSphere& LightBounds, float& NearDepth, float& FarDepth);

	// Replicate SetupLightCloudTransmittanceParameters (VolumetricCloudRendering.cpp, not exported): the cloud shadow
	// map of an atmosphere directional light that casts cloud shadows on surfaces. Returns whether it applies.
	bool SetupLightCloudTransmittanceParameters(FRDGBuilder& GraphBuilder, const FScene* Scene, const FViewInfo& View,
		const FLightSceneInfo* LightSceneInfo, FLightCloudTransmittanceParameters& OutParameters);

	// Replicate IsLightAtmospherePerPixelTransmittanceEnabled (SkyAtmosphereRendering.cpp, not exported): an
	// atmosphere directional light with per-pixel atmosphere transmittance
	bool IsLightAtmospherePerPixelTransmittanceEnabled(const FScene* Scene, const FViewInfo& View, const FLightSceneInfo* LightSceneInfo);

	// Replicate ScreenSpaceRayTracing::ShouldRenderScreenSpaceReflections (not exported): the engine's choice of
	// SSR for the view (show flag, reflection method, r.SSR.Quality, post process SSR intensity)
	bool ShouldRenderScreenSpaceReflections(const FViewInfo& View);

	// Replicate ScreenSpaceRayTracing::GetSSRQualityForView (not exported): r.SSR.Quality capped by the
	// post-process SSR quality, Low..Epic
	ESSRQuality GetScreenSpaceReflectionQuality(const FViewInfo& View);

	// Replicate the engine's SSRParams (ScreenSpaceRayTracing::ComputeSSRParams, not exported) for the view's SSR
	// quality: x = intensity (0..1), y = roughness mask scale
	FVector4f GetScreenSpaceReflectionParams(const FViewInfo& View, ESSRQuality SSRQuality);
}

//=============================================================================
// Shadow Helper Functions
//=============================================================================

namespace NPRLightRenderingUtils
{
	// Helper to get shadow info for a light from VisibleLightInfos
	const FProjectedShadowInfo* GetFirstWholeSceneShadowForLight(
		const FVisibleLightInfo& VisibleLightInfo);
	
	// Get the CSM cascades of a directional light rendered for View, sorted by cascade index
	// Returns number of cascades found (up to 4)
	int32 GetAllWholeSceneDirectionalShadows(
		const FViewInfo& View,
		const FVisibleLightInfo& VisibleLightInfo,
		TArray<const FProjectedShadowInfo*, TInlineAllocator<4>>& OutCascades);

	//=========================================================================
	// Replicated engine functions that are not exported with RENDERER_API
	//=========================================================================

	// FProjectedShadowInfo::GetWorldToShadowMatrix (not exported) from translated world space, as the
	// engine's forward CSM setup builds it (LightGridInjection.cpp): xy = shadow atlas UV, z = normalized depth
	FMatrix GetTranslatedWorldToShadowMatrix(const FProjectedShadowInfo* ShadowInfo, const FViewInfo& View);

	// Replicate FProjectedShadowInfo::GetShaderReceiverDepthBias (not exported)
	// Min of the NoL lerp that softens the PCF transition at grazing angles (0: most bias, 1: none)
	float GetShaderReceiverDepthBias(const FProjectedShadowInfo* ShadowInfo);
	
	// Replicate FProjectedShadowInfo::ComputeTransitionSize (not exported)
	// Returns the soft PCF transition size for shadow depth comparison
	// SoftTransitionScale = 1.0f / ComputeTransitionSize()
	float ComputeTransitionSize(const FProjectedShadowInfo* ShadowInfo);

	// Whether Nanite meshes are drawn into the non-virtual shadow maps of this view family, as decided in
	// FSceneRenderer::RenderShadowDepthMapAtlases (inline there). Nanite::EmitShadowMap writes their
	// depth with the constant bias only, without the slope bias.
	bool AreNaniteShadowCastersDrawn(const FViewInfo& View);
}
