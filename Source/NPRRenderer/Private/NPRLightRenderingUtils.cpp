// NPR Light Rendering Utilities Implementation
// Replicates engine functions that are not exported with RENDERER_API

#include "NPRLightRenderingUtils.h"  // Now in Public folder
#include "NPRRendererModule.h"
#include "RHIResourceUtils.h"
#include "ScenePrivate.h"
#include "SceneManagement.h"  // For FLightRenderParameters
#include "HAL/IConsoleManager.h"
#include "ReadOnlyCVARCache.h"  // For FReadOnlyCVARCache::SupportSkyAtmosphere
#include "SystemTextures.h"  // For GSystemTextures
#include "Rendering/NaniteStreamingManager.h"  // Nanite::GStreamingManager

//=============================================================================
// Shader Implementation
//=============================================================================

IMPLEMENT_GLOBAL_SHADER(FNPRDeferredLightVS, "/Engine/Private/DeferredLightVertexShaders.usf", "VertexMain", SF_Vertex);

bool FNPRDeferredLightVS::ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
{
	return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
}

void FNPRDeferredLightVS::ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
{
	FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
}

//=============================================================================
// NPR Stenciling Geometry - Sphere Vertex Buffer
//=============================================================================

void NPRStencilingGeometry::FNPRStencilSphereVertexBuffer::InitRHI(FRHICommandListBase& RHICmdList)
{
	const int32 NumVerts = (NumSides + 1) * (NumRings + 1);
	const float RadiansPerRingSegment = UE_PI / (float)NumRings;
	float Radius = 1.0f;
	
	TArray<FVector4f> ArcVerts;
	ArcVerts.Empty(NumRings + 1);
	for (int32 i = 0; i < NumRings + 1; i++)
	{
		const float Angle = i * RadiansPerRingSegment;
		ArcVerts.Add(FVector4f(0.0f, FMath::Sin(Angle), FMath::Cos(Angle), 0.0f));
	}
	
	TArray<FVector4f> Verts;
	Verts.Empty(NumVerts);
	const FVector3f Center = FVector3f(0, 0, 0);
	for (int32 s = 0; s < NumSides + 1; s++)
	{
		FRotator3f ArcRotator(0, 360.f * ((float)s / NumSides), 0);
		FRotationMatrix44f ArcRot(ArcRotator);
		
		for (int32 v = 0; v < NumRings + 1; v++)
		{
			FVector3f ArcVert = FVector3f(ArcVerts[v].X, ArcVerts[v].Y, ArcVerts[v].Z);
			Verts.Add(FVector4f(Center + Radius * ArcRot.TransformPosition(ArcVert), 1.0f));
		}
	}
	
	NumSphereVerts = Verts.Num();
	VertexBufferRHI = UE::RHIResourceUtils::CreateVertexBufferFromArray(RHICmdList, TEXT("NPRStencilSphereVB"), EBufferUsageFlags::Static, MakeConstArrayView(Verts));
}

void NPRStencilingGeometry::FNPRStencilSphereVertexBuffer::CalcTransform(FVector4f& OutPosAndScale, const FSphere& Sphere, const FVector& PreViewTranslation, bool bConservativelyBoundSphere)
{
	float Radius = Sphere.W;
	if (bConservativelyBoundSphere)
	{
		const float RadiansPerRingSegment = UE_PI / (float)NumRings;
		Radius /= FMath::Cos(RadiansPerRingSegment);
	}
	
	const FVector3f Translate(Sphere.Center + PreViewTranslation);
	OutPosAndScale = FVector4f(Translate, Radius);
}

//=============================================================================
// NPR Stenciling Geometry - Sphere Index Buffer
//=============================================================================

void NPRStencilingGeometry::FNPRStencilSphereIndexBuffer::InitRHI(FRHICommandListBase& RHICmdList)
{
	TArray<uint16> Indices;
	Indices.Reserve(NumSides * NumRings * 6);
	
	for (int32 s = 0; s < NumSides; s++)
	{
		const int32 a0start = (s + 0) * (NumRings + 1);
		const int32 a1start = (s + 1) * (NumRings + 1);
		
		for (int32 r = 0; r < NumRings; r++)
		{
			Indices.Add(a0start + r + 0);
			Indices.Add(a1start + r + 0);
			Indices.Add(a0start + r + 1);
			Indices.Add(a1start + r + 0);
			Indices.Add(a1start + r + 1);
			Indices.Add(a0start + r + 1);
		}
	}
	
	NumIndices = Indices.Num();
	IndexBufferRHI = UE::RHIResourceUtils::CreateIndexBufferFromArray(RHICmdList, TEXT("NPRStencilSphereIB"), EBufferUsageFlags::Static, MakeConstArrayView(Indices));
}

//=============================================================================
// NPR Stenciling Geometry - Cone Vertex Buffer
// Matches engine's FStencilConeVertexBuffer (LightRendering.cpp)
// All vertices are zero — actual geometry is generated procedurally in the vertex shader
//=============================================================================

void NPRStencilingGeometry::FNPRStencilConeVertexBuffer::InitRHI(FRHICommandListBase& RHICmdList)
{
	TArray<FVector4f> Verts;
	Verts.Empty(NumVerts);
	for (int32 s = 0; s < NumVerts; s++)
	{
		Verts.Emplace(0, 0, 0, 0);
	}
	VertexBufferRHI = UE::RHIResourceUtils::CreateVertexBufferFromArray(RHICmdList, TEXT("NPRStencilConeVB"), EBufferUsageFlags::Static, MakeConstArrayView(Verts));
}

//=============================================================================
// NPR Stenciling Geometry - Cone Index Buffer
// Matches engine's FStencilConeIndexBuffer (LightRendering.cpp)
// Two grids: cone body (0..NumSides*NumSlices-1) + spherical cap (NumSides*NumSlices..NumVerts-1)
//=============================================================================

void NPRStencilingGeometry::FNPRStencilConeIndexBuffer::InitRHI(FRHICommandListBase& RHICmdList)
{
	TArray<uint16> Indices;
	Indices.Empty((NumSlices - 1) * NumSides * 12);

	// Generate triangles for the cone body vertices
	for (int32 SliceIndex = 0; SliceIndex < NumSlices - 1; SliceIndex++)
	{
		for (int32 SideIndex = 0; SideIndex < NumSides; SideIndex++)
		{
			const int32 CurrentIndex = SliceIndex * NumSides + SideIndex % NumSides;
			const int32 NextSideIndex = SliceIndex * NumSides + (SideIndex + 1) % NumSides;
			const int32 NextSliceIndex = (SliceIndex + 1) * NumSides + SideIndex % NumSides;
			const int32 NextSliceAndSideIndex = (SliceIndex + 1) * NumSides + (SideIndex + 1) % NumSides;

			Indices.Add(CurrentIndex);
			Indices.Add(NextSideIndex);
			Indices.Add(NextSliceIndex);
			Indices.Add(NextSliceIndex);
			Indices.Add(NextSideIndex);
			Indices.Add(NextSliceAndSideIndex);
		}
	}

	// Generate triangles for the spherical cap vertices (offset by NumSides * NumSlices)
	// NOTE: Winding order is intentionally reversed vs cone body (engine LightRendering.cpp:359-374)
	// Body uses (Current, NextSide, NextSlice) but cap uses (Current, NextSlice, NextSide)
	// This ensures outward-facing normals for the cap's different orientation
	const int32 CapIndexStart = NumSides * NumSlices;
	for (int32 SliceIndex = 0; SliceIndex < NumSlices - 1; SliceIndex++)
	{
		for (int32 SideIndex = 0; SideIndex < NumSides; SideIndex++)
		{
			const int32 CurrentIndex = SliceIndex * NumSides + SideIndex % NumSides + CapIndexStart;
			const int32 NextSideIndex = SliceIndex * NumSides + (SideIndex + 1) % NumSides + CapIndexStart;
			const int32 NextSliceIndex = (SliceIndex + 1) * NumSides + SideIndex % NumSides + CapIndexStart;
			const int32 NextSliceAndSideIndex = (SliceIndex + 1) * NumSides + (SideIndex + 1) % NumSides + CapIndexStart;

			Indices.Add(CurrentIndex);
			Indices.Add(NextSliceIndex);
			Indices.Add(NextSideIndex);
			Indices.Add(NextSideIndex);
			Indices.Add(NextSliceIndex);
			Indices.Add(NextSliceAndSideIndex);
		}
	}

	NumIndices = Indices.Num();
	IndexBufferRHI = UE::RHIResourceUtils::CreateIndexBufferFromArray(RHICmdList, TEXT("NPRStencilConeIB"), EBufferUsageFlags::Static, MakeConstArrayView(Indices));
}

//=============================================================================
// NPR Stenciling Geometry - Global Resources
//=============================================================================

TGlobalResource<NPRStencilingGeometry::FNPRStencilSphereVertexBuffer> NPRStencilingGeometry::GNPRStencilSphereVertexBuffer;
TGlobalResource<NPRStencilingGeometry::FNPRStencilSphereIndexBuffer> NPRStencilingGeometry::GNPRStencilSphereIndexBuffer;
TGlobalResource<NPRStencilingGeometry::FNPRStencilConeVertexBuffer> NPRStencilingGeometry::GNPRStencilConeVertexBuffer;
TGlobalResource<NPRStencilingGeometry::FNPRStencilConeIndexBuffer> NPRStencilingGeometry::GNPRStencilConeIndexBuffer;

//=============================================================================
// NPR Stenciling Geometry - Draw Functions
//=============================================================================

void NPRStencilingGeometry::DrawSphere(FRHICommandList& RHICmdList)
{
	RHICmdList.SetStreamSource(0, GNPRStencilSphereVertexBuffer.VertexBufferRHI, 0);
	RHICmdList.DrawIndexedPrimitive(
		GNPRStencilSphereIndexBuffer.IndexBufferRHI,
		0, 0,
		GNPRStencilSphereVertexBuffer.GetVertexCount(),
		0,
		GNPRStencilSphereIndexBuffer.GetIndexCount() / 3,
		1);
}

void NPRStencilingGeometry::DrawCone(FRHICommandList& RHICmdList)
{
	RHICmdList.SetStreamSource(0, GNPRStencilConeVertexBuffer.VertexBufferRHI, 0);
	RHICmdList.DrawIndexedPrimitive(
		GNPRStencilConeIndexBuffer.IndexBufferRHI,
		0, 0,
		FNPRStencilConeIndexBuffer::NumVerts,
		0,
		GNPRStencilConeIndexBuffer.GetIndexCount() / 3,
		1);
}

//=============================================================================
// NPR Stenciling Geometry Shader Parameters
//=============================================================================

FNPRStencilingGeometryParameters NPRLightRenderingUtils::GetStencilingGeometryParameters(const FVector4f& InStencilingGeometryPosAndScale)
{
	FNPRStencilingGeometryParameters Out;
	Out.StencilingGeometryPosAndScale = InStencilingGeometryPosAndScale;
	Out.StencilingConeParameters = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	Out.StencilingConeTransform = FMatrix44f::Identity;
	return Out;
}

FNPRStencilingGeometryParameters NPRLightRenderingUtils::GetStencilingGeometryParameters(const FSceneView& View, const FLightSceneInfo* LightSceneInfo)
{
	FNPRStencilingGeometryParameters Out;
	
	if (LightSceneInfo->Proxy->GetLightType() == LightType_Point ||
		LightSceneInfo->Proxy->GetLightType() == LightType_Rect)
	{
		NPRStencilingGeometry::GNPRStencilSphereVertexBuffer.CalcTransform(
			Out.StencilingGeometryPosAndScale,
			LightSceneInfo->Proxy->GetBoundingSphere(),
			View.ViewMatrices.GetPreViewTranslation());
		Out.StencilingConeParameters = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
		Out.StencilingConeTransform = FMatrix44f::Identity;
	}
	else if (LightSceneInfo->Proxy->GetLightType() == LightType_Spot)
	{
		const FMatrix WorldToTranslatedWorld = FTranslationMatrix(View.ViewMatrices.GetPreViewTranslation());
		Out.StencilingGeometryPosAndScale = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
		Out.StencilingConeTransform = FMatrix44f(LightSceneInfo->Proxy->GetLightToWorld() * WorldToTranslatedWorld);
		Out.StencilingConeParameters = FVector4f(
			NPRStencilingGeometry::FNPRStencilConeIndexBuffer::NumSides,
			NPRStencilingGeometry::FNPRStencilConeIndexBuffer::NumSlices,
			LightSceneInfo->Proxy->GetOuterConeAngle(),
			LightSceneInfo->Proxy->GetRadius());
	}
	
	return Out;
}

//=============================================================================
// Fullscreen Rectangle Parameters
//=============================================================================

FNPRDrawFullScreenRectangleParameters NPRLightRenderingUtils::GetFullScreenRectParameters(
	float X, float Y,
	float SizeX, float SizeY,
	float U, float V,
	float SizeU, float SizeV,
	FIntPoint TargetSize,
	FIntPoint TextureSize)
{
	FNPRDrawFullScreenRectangleParameters Out;
	
	Out.PosScaleBias = FVector4f(SizeX, SizeY, X, Y);
	Out.UVScaleBias = FVector4f(SizeU, SizeV, U, V);
	Out.InvTargetSizeAndTextureSize = FVector4f(
		1.0f / TargetSize.X, 1.0f / TargetSize.Y,
		1.0f / TextureSize.X, 1.0f / TextureSize.Y);
	
	return Out;
}

//=============================================================================
// FNPRDeferredLightVS::GetParameters
//=============================================================================

FNPRDeferredLightVS::FParameters FNPRDeferredLightVS::GetParameters(const FViewInfo& View, bool bBindViewUniform)
{
	FParameters Out;
	if (bBindViewUniform)
	{
		Out.View = View.ViewUniformBuffer;
	}
	Out.Geometry = NPRLightRenderingUtils::GetStencilingGeometryParameters(FVector4f(0, 0, 0, 0));
	Out.FullScreenRect = NPRLightRenderingUtils::GetFullScreenRectParameters(
		0, 0,
		View.ViewRect.Width(), View.ViewRect.Height(),
		View.ViewRect.Min.X, View.ViewRect.Min.Y,
		View.ViewRect.Width(), View.ViewRect.Height(),
		View.ViewRect.Size(),
		View.GetSceneTexturesConfig().Extent);
	
	return Out;
}

FNPRDeferredLightVS::FParameters FNPRDeferredLightVS::GetParameters(const FViewInfo& View, const FLightSceneInfo* LightSceneInfo, bool bBindViewUniform)
{
	FParameters Out;
	if (bBindViewUniform)
	{
		Out.View = View.ViewUniformBuffer;
	}
	Out.Geometry = NPRLightRenderingUtils::GetStencilingGeometryParameters(View, LightSceneInfo);
	Out.FullScreenRect = NPRLightRenderingUtils::GetFullScreenRectParameters(0, 0, 0, 0, 0, 0, 0, 0, FIntPoint(1, 1), FIntPoint(1, 1));
	return Out;
}

FNPRDeferredLightVS::FParameters FNPRDeferredLightVS::GetParameters(const FViewInfo& View,
	float X, float Y,
	float SizeX, float SizeY,
	float U, float V,
	float SizeU, float SizeV,
	FIntPoint TargetSize,
	FIntPoint TextureSize,
	bool bBindViewUniform)
{
	FParameters Out;
	if (bBindViewUniform)
	{
		Out.View = View.ViewUniformBuffer;
	}
	Out.Geometry = NPRLightRenderingUtils::GetStencilingGeometryParameters(FVector4f(0, 0, 0, 0));
	Out.FullScreenRect = NPRLightRenderingUtils::GetFullScreenRectParameters(X, Y, SizeX, SizeY, U, V, SizeU, SizeV, TargetSize, TextureSize);
	return Out;
}

//=============================================================================
// ShouldRenderLight - Replicated from LightSceneInfo.cpp
//=============================================================================

// Helper: Check if light is in desired scene subset (same as engine's IsInDesiredSceneSubset)
static bool IsInDesiredSceneSubset(const FViewInfo& View, FLightSceneProxy* Proxy)
{
	if (!View.bStaticSceneOnly)
	{
		return true;
	}
	// For static scene only views (e.g., reflection captures), only render non-movable lights
	return !Proxy->IsMovable();
}

bool NPRLightRenderingUtils::ShouldRenderLight(const FLightSceneInfo* LightSceneInfo, const FViewInfo& View, bool bOffscreen)
{
	if (!LightSceneInfo || !LightSceneInfo->Proxy)
	{
		return false;
	}
	
	FLightSceneProxy* Proxy = LightSceneInfo->Proxy;
	
	// Check if light is in view frustum
	bool bLocalVisible = LightSceneInfo->bVisible;
	
	// Check visibility based on Id bounds
	if (LightSceneInfo->Id.GetIndex() < View.VisibleLightInfos.Num())
	{
		bLocalVisible = bLocalVisible && (bOffscreen 
			? View.VisibleLightInfos[LightSceneInfo->Id].bInDrawRange 
			: View.VisibleLightInfos[LightSceneInfo->Id].bInViewFrustum);
	}
	
#if !UE_BUILD_SHIPPING
	// Check show flags
	switch (Proxy->GetLightType())
	{
		case LightType_Directional:
			if (!View.Family->EngineShowFlags.DirectionalLights)
			{
				bLocalVisible = false;
			}
			break;
		case LightType_Point:
			if (!View.Family->EngineShowFlags.PointLights)
			{
				bLocalVisible = false;
			}
			break;
		case LightType_Spot:
			if (!View.Family->EngineShowFlags.SpotLights)
			{
				bLocalVisible = false;
			}
			break;
		case LightType_Rect:
			if (!View.Family->EngineShowFlags.RectLights)
			{
				bLocalVisible = false;
			}
			break;
	}
#endif
	
	// Skip lights with zero color (same as engine's ShouldRenderLightViewIndependent)
	if (Proxy->GetColor().IsAlmostBlack())
	{
		bLocalVisible = false;
	}
	
	// Static (fully baked) lights are handled by lightmaps — render only Stationary/Movable. The engine
	// also renders unbuilt static lights (IsPrecomputedLightingValid()), but that isn't exported, so an
	// unbuilt static light won't preview under NPR.
	if (Proxy->HasStaticLighting())
	{
		bLocalVisible = false;
	}
	
	// === Additional engine checks (same as LightSceneInfo.cpp ShouldRenderLight) ===
	
	// Static scene subset check - for reflection captures, only render non-movable lights
	if (!IsInDesiredSceneSubset(View, Proxy))
	{
		bLocalVisible = false;
	}
	
	// View lighting channel mask check - lights can specify which views they affect
	if (!(Proxy->GetViewLightingChannelMask() & View.ViewLightingChannelMask))
	{
		bLocalVisible = false;
	}
	
	// Lighting channel check - only render lights in default channel, or if there are primitives outside default channel
	if (!(Proxy->GetLightingChannelMask() & GetDefaultLightingChannelMask() || View.bUsesLightingChannels || bOffscreen))
	{
		bLocalVisible = false;
	}
	
	return bLocalVisible;
}

//=============================================================================
// Depth bounds test (LightRendering.cpp)
//=============================================================================

// r.AllowDepthBoundsTest is not render thread safe: the engine reads the int it refers to on the render thread, and
// reading it through the console variable there logs a warning. A sink copies it on the game thread instead.
static int32 GNPRAllowDepthBoundsTest = 1;

static void UpdateNPRAllowDepthBoundsTest()
{
	const IConsoleVariable* CVarAllowDepthBoundsTest = IConsoleManager::Get().FindConsoleVariable(TEXT("r.AllowDepthBoundsTest"), false);
	GNPRAllowDepthBoundsTest = CVarAllowDepthBoundsTest ? CVarAllowDepthBoundsTest->GetInt() : 1;
}

static FAutoConsoleVariableSink CVarSinkNPRAllowDepthBoundsTest(FConsoleCommandDelegate::CreateStatic(&UpdateNPRAllowDepthBoundsTest));

bool NPRLightRenderingUtils::UseDepthBoundsTest()
{
	return GSupportsDepthBoundsTest && GNPRAllowDepthBoundsTest != 0;
}

bool NPRLightRenderingUtils::SetupLightCloudTransmittanceParameters(FRDGBuilder& GraphBuilder, const FScene* Scene,
	const FViewInfo& View, const FLightSceneInfo* LightSceneInfo, FLightCloudTransmittanceParameters& OutParameters)
{
	OutParameters.CloudShadowmapSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();

	const FVolumetricCloudRenderSceneInfo* CloudInfo = Scene ? Scene->GetVolumetricCloudSceneInfo() : nullptr;
	for (int32 LightIndex = 0; CloudInfo && LightSceneInfo && LightIndex < NUM_ATMOSPHERE_LIGHTS; LightIndex++)
	{
		const FLightSceneInfo* AtmosphereLight = Scene->AtmosphereLights[LightIndex];
		const float CloudShadowStrength = AtmosphereLight ? AtmosphereLight->Proxy->GetCloudShadowOnSurfaceStrength() : 0.0f;
		if (AtmosphereLight == LightSceneInfo && View.VolumetricCloudShadowRenderTarget[LightIndex] && CloudShadowStrength > 0.0f)
		{
			const FVolumetricCloudCommonShaderParameters& CloudParameters = CloudInfo->GetVolumetricCloudCommonShaderParameters();
			OutParameters.CloudShadowmapTexture = View.VolumetricCloudShadowRenderTarget[LightIndex];
			OutParameters.CloudShadowmapFarDepthKm = CloudParameters.CloudShadowmapFarDepthKm[LightIndex].X;
			OutParameters.CloudShadowmapTranslatedWorldToLightClipMatrix = CloudParameters.CloudShadowmapTranslatedWorldToLightClipMatrix[LightIndex];
			OutParameters.CloudShadowmapStrength = CloudShadowStrength;
			return true;
		}
	}

	OutParameters.CloudShadowmapTexture = GSystemTextures.GetBlackDummy(GraphBuilder);
	OutParameters.CloudShadowmapFarDepthKm = 1.0f;
	OutParameters.CloudShadowmapTranslatedWorldToLightClipMatrix = FMatrix44f::Identity;
	OutParameters.CloudShadowmapStrength = 0.0f;
	return false;
}

bool NPRLightRenderingUtils::IsLightAtmospherePerPixelTransmittanceEnabled(const FScene* Scene, const FViewInfo& View,
	const FLightSceneInfo* LightSceneInfo)
{
	// ShouldRenderSkyAtmosphere (SkyAtmosphereRendering.cpp, not exported), then the light must be an atmosphere light
	static const TConsoleVariableData<int32>* CVarSkyAtmosphere = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.SkyAtmosphere"));
	if (!Scene || !LightSceneInfo || !Scene->HasSkyAtmosphere() || !View.Family->EngineShowFlags.Atmosphere
		|| !FReadOnlyCVARCache::SupportSkyAtmosphere() || CVarSkyAtmosphere->GetValueOnRenderThread() <= 0)
	{
		return false;
	}
	return (Scene->AtmosphereLights[0] == LightSceneInfo || Scene->AtmosphereLights[1] == LightSceneInfo)
		&& LightSceneInfo->Proxy->GetUsePerPixelAtmosphereTransmittance();
}

// r.SSR.Quality (TAutoConsoleVariable in ScreenSpaceRayTracing.cpp), read on the render thread as the engine does
static int32 GetSSRQualityCVar()
{
	static const TConsoleVariableData<int32>* CVarSSRQuality = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.SSR.Quality"));
	return CVarSSRQuality ? CVarSSRQuality->GetValueOnRenderThread() : 0;
}

bool NPRLightRenderingUtils::ShouldRenderScreenSpaceReflections(const FViewInfo& View)
{
	// Engine HasRayTracedOverlay: path tracing replaces the raster image (its ray tracing debug overlay test is private)
	const bool bRayTracedOverlay = !View.Family->Views.IsEmpty()
		&& IsRayTracingEnabled(View.Family->Views[0]->GetShaderPlatform())
		&& View.Family->EngineShowFlags.PathTracing;

	if (!View.Family->EngineShowFlags.ScreenSpaceReflections
		// Other reflection methods fall back to SSR, as in the engine
		|| View.FinalPostProcessSettings.ReflectionMethod == EReflectionMethod::None
		|| bRayTracedOverlay
		|| View.bIsReflectionCapture)
	{
		return false;
	}

	// No view state (e.g. thumbnails): no history, the engine skips SSR
	if (!View.State)
	{
		return false;
	}

	if (GetSSRQualityCVar() <= 0)
	{
		return false;
	}

	// The engine's forward-shading test is not needed: this pass runs only from the deferred base pass hook
	return View.FinalPostProcessSettings.ScreenSpaceReflectionIntensity >= 1.0f;
}

ESSRQuality NPRLightRenderingUtils::GetScreenSpaceReflectionQuality(const FViewInfo& View)
{
	// VisualizeSSR is not drawn here
	const int32 SSRQualityCVar = FMath::Clamp(GetSSRQualityCVar(), 0, int32(ESSRQuality::MAX) - 1);
	const float PostProcessQuality = View.FinalPostProcessSettings.ScreenSpaceReflectionQuality;
	if (PostProcessQuality >= 80.0f && SSRQualityCVar >= 4)
	{
		return ESSRQuality::Epic;
	}
	if (PostProcessQuality >= 60.0f && SSRQualityCVar >= 3)
	{
		return ESSRQuality::High;
	}
	if (PostProcessQuality >= 40.0f && SSRQualityCVar >= 2)
	{
		return ESSRQuality::Medium;
	}
	return ESSRQuality::Low;
}

FVector4f NPRLightRenderingUtils::GetScreenSpaceReflectionParams(const FViewInfo& View, ESSRQuality SSRQuality)
{
	// ComputeRoughnessMaskScale: fade(Roughness) = Roughness * Scale + 2 is 1 at MaxRoughness / 2 and 0 at
	// MaxRoughness; below High quality the range is halved
	const float MaxRoughness = FMath::Clamp(View.FinalPostProcessSettings.ScreenSpaceReflectionMaxRoughness, 0.01f, 1.0f);
	const float RoughnessMaskScale = -2.0f / MaxRoughness * (SSRQuality < ESSRQuality::High ? 2.0f : 1.0f);

	// ComputeSSRParams.r
	const float Intensity = FMath::Clamp(View.FinalPostProcessSettings.ScreenSpaceReflectionIntensity * 0.01f, 0.0f, 1.0f);

	// .b (stencil discard) and .a (frame random) are not read by ScreenSpaceReflections
	return FVector4f(Intensity, RoughnessMaskScale, 0.0f, 0.0f);
}

void NPRLightRenderingUtils::CalculateLightNearFarDepthFromBounds(const FViewInfo& View, const FSphere& LightBounds, float& NearDepth, float& FarDepth)
{
	const FMatrix ViewProjection = View.ViewMatrices.GetWorldToClip();
	const FVector ViewDirection = View.GetViewDirection();

	// Bounds center pushed along the view direction by its radius
	const FVector FarPoint = LightBounds.Center + LightBounds.W * ViewDirection;
	const FVector4 FarPoint4Clip = ViewProjection.TransformFVector4(FVector4(FarPoint, 1.f));
	FarDepth = FarPoint4Clip.Z / FarPoint4Clip.W;

	// Bounds center pulled back along the view direction by its radius
	const FVector NearPoint = LightBounds.Center - LightBounds.W * ViewDirection;
	const FVector4 NearPoint4Clip = ViewProjection.TransformFVector4(FVector4(NearPoint, 1.f));
	NearDepth = NearPoint4Clip.Z / NearPoint4Clip.W;

	// Behind the view: the near clip plane's depth (1 with reversed Z)
	if (NearPoint4Clip.W < 0)
	{
		NearDepth = 1;
	}
	if (FarPoint4Clip.W < 0)
	{
		FarDepth = 1;
	}

	NearDepth = FMath::Clamp(NearDepth, 0.0f, 1.0f);
	FarDepth = FMath::Clamp(FarDepth, 0.0f, 1.0f);
}

//=============================================================================
// GetFirstWholeSceneShadowForLight - Helper to find shadow info for a light
// For CSM, prioritizes cascade 0 (nearest cascade) which has the highest resolution
// for close objects. This matches how engine renders directional light shadows.
//=============================================================================

const FProjectedShadowInfo* NPRLightRenderingUtils::GetFirstWholeSceneShadowForLight(
	const FVisibleLightInfo& VisibleLightInfo)
{
	const FProjectedShadowInfo* BestShadow = nullptr;
	int32 BestCascadeIndex = INT_MAX;
	
	for (int32 ShadowIndex = 0; ShadowIndex < VisibleLightInfo.ShadowsToProject.Num(); ShadowIndex++)
	{
		FProjectedShadowInfo* ProjectedShadowInfo = VisibleLightInfo.ShadowsToProject[ShadowIndex];

		if (ProjectedShadowInfo->bAllocated
			&& ProjectedShadowInfo->bWholeSceneShadow
			&& !ProjectedShadowInfo->bRayTracedDistanceField)
		{
			// For CSM, prefer cascade 0 (nearest, highest resolution)
			const int32 CascadeIndex = ProjectedShadowInfo->CascadeSettings.ShadowSplitIndex;
			if (CascadeIndex < BestCascadeIndex)
			{
				BestCascadeIndex = CascadeIndex;
				BestShadow = ProjectedShadowInfo;
			}
		}
	}
	return BestShadow;
}

//=============================================================================
// GetAllWholeSceneDirectionalShadows - CSM cascades of View, nearest (cascade 0) first
//=============================================================================

int32 NPRLightRenderingUtils::GetAllWholeSceneDirectionalShadows(
	const FViewInfo& View,
	const FVisibleLightInfo& VisibleLightInfo,
	TArray<const FProjectedShadowInfo*, TInlineAllocator<4>>& OutCascades)
{
	OutCascades.Reset();

	for (const FProjectedShadowInfo* ProjectedShadowInfo : VisibleLightInfo.ShadowsToProject)
	{
		// Cascades are rendered per view; stereo views may share the primary view's (same test as the
		// engine's forward CSM setup in LightGridInjection.cpp)
		if (ProjectedShadowInfo->DependentView
			&& ProjectedShadowInfo->DependentView != &View
			&& ProjectedShadowInfo->DependentView != View.GetPrimaryView())
		{
			continue;
		}

		if (ProjectedShadowInfo->bAllocated
			&& ProjectedShadowInfo->bWholeSceneShadow
			&& ProjectedShadowInfo->bDirectionalLight
			&& !ProjectedShadowInfo->bRayTracedDistanceField
			&& ProjectedShadowInfo->CascadeSettings.ShadowSplitIndex >= 0)  // Valid CSM cascade
		{
			OutCascades.Add(ProjectedShadowInfo);
		}
	}

	// TArray::Sort dereferences pointers, so the predicate receives references
	OutCascades.Sort([](const FProjectedShadowInfo& A, const FProjectedShadowInfo& B)
	{
		return A.CascadeSettings.ShadowSplitIndex < B.CascadeSettings.ShadowSplitIndex;
	});

	// The shader holds 4 cascades
	if (OutCascades.Num() > 4)
	{
		OutCascades.SetNum(4);
	}
	return OutCascades.Num();
}

//=============================================================================
// GetTranslatedWorldToShadowMatrix - translated world position -> shadow atlas UV and depth
// FProjectedShadowInfo::GetWorldToShadowMatrix preceded by translated world -> world, as the engine's
// forward CSM setup (LightGridInjection.cpp). The two translations are combined in double precision so
// the float matrix only carries the camera-relative offset.
//=============================================================================

FMatrix NPRLightRenderingUtils::GetTranslatedWorldToShadowMatrix(const FProjectedShadowInfo* ShadowInfo, const FViewInfo& View)
{
	const FIntPoint ShadowBufferResolution = ShadowInfo->GetShadowBufferResolution();
	const float InvBufferResolutionX = 1.0f / (float)ShadowBufferResolution.X;
	const float ShadowResolutionFractionX = 0.5f * (float)ShadowInfo->ResolutionX * InvBufferResolutionX;
	const float InvBufferResolutionY = 1.0f / (float)ShadowBufferResolution.Y;
	const float ShadowResolutionFractionY = 0.5f * (float)ShadowInfo->ResolutionY * InvBufferResolutionY;

	return
		// Translated world (camera) -> the shadow's translated world
		FTranslationMatrix(ShadowInfo->PreShadowTranslation - View.ViewMatrices.GetPreViewTranslation()) *
		// The shadow's post projection space; the same transform that rendered the shadow depths
		FMatrix(ShadowInfo->TranslatedWorldToClipInnerMatrix) *
		// x and y to texture coordinates of this shadow's rectangle in the atlas, z normalized by
		// MaxSubjectDepth as the shadow depths were written
		FMatrix(
			FPlane(ShadowResolutionFractionX, 0, 0, 0),
			FPlane(0, -ShadowResolutionFractionY, 0, 0),
			FPlane(0, 0, ShadowInfo->InvMaxSubjectDepth, 0),
			FPlane(
				(ShadowInfo->X + ShadowInfo->BorderSize) * InvBufferResolutionX + ShadowResolutionFractionX,
				(ShadowInfo->Y + ShadowInfo->BorderSize) * InvBufferResolutionY + ShadowResolutionFractionY,
				0,
				1));
}

//=============================================================================
// Engine shadow CVars, read like the engine reads them (render-thread value). Looked up once; the
// function-local statics are thread-safe and the variables live as long as the console manager.
//=============================================================================

static float GetEngineCVarOnRenderThread(const TConsoleVariableData<float>* CVar, float DefaultValue)
{
	return CVar ? CVar->GetValueOnRenderThread() : DefaultValue;
}

//=============================================================================
// AreNaniteShadowCastersDrawn - the condition of FSceneRenderer::RenderShadowDepthMapAtlases
//=============================================================================

bool NPRLightRenderingUtils::AreNaniteShadowCastersDrawn(const FViewInfo& View)
{
	static const TConsoleVariableData<int32>* CVarNaniteShadows = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.Shadow.Nanite"));

	return UseNanite(View.GetShaderPlatform())
		&& View.Family->EngineShowFlags.NaniteMeshes
		&& (CVarNaniteShadows ? CVarNaniteShadows->GetValueOnRenderThread() != 0 : true)
		&& Nanite::GStreamingManager.HasResourceEntries();
}

//=============================================================================
// GetShaderReceiverDepthBias - FProjectedShadowInfo::GetShaderReceiverDepthBias (not exported)
// The engine's deferred shadow projection uses it (SHADING_PATH_DEFERRED is 1 for every PC shader)
//=============================================================================

float NPRLightRenderingUtils::GetShaderReceiverDepthBias(const FProjectedShadowInfo* ShadowInfo)
{
	static const TConsoleVariableData<float>* CVarCSMReceiverBias = IConsoleManager::Get().FindTConsoleVariableDataFloat(TEXT("r.Shadow.CSMReceiverBias"));
	static const TConsoleVariableData<float>* CVarRectLightReceiverBias = IConsoleManager::Get().FindTConsoleVariableDataFloat(TEXT("r.Shadow.RectLightReceiverBias"));
	static const TConsoleVariableData<float>* CVarSpotLightReceiverBias = IConsoleManager::Get().FindTConsoleVariableDataFloat(TEXT("r.Shadow.SpotLightReceiverBias"));

	float ShadowReceiverBias = 1;
	switch (ShadowInfo->GetLightSceneInfo().Proxy->GetLightType())
	{
	case LightType_Directional	: ShadowReceiverBias = GetEngineCVarOnRenderThread(CVarCSMReceiverBias, 0.9f); break;
	case LightType_Rect			: ShadowReceiverBias = GetEngineCVarOnRenderThread(CVarRectLightReceiverBias, 0.3f); break;
	case LightType_Spot			: ShadowReceiverBias = GetEngineCVarOnRenderThread(CVarSpotLightReceiverBias, 0.5f); break;
	case LightType_Point		: ShadowReceiverBias = ShadowInfo->GetShaderSlopeDepthBias(); break;
	}

	// Min lerp value for depth biasing. 0: max bias when NoL == 0, 1: no bias
	return 1.0f - FMath::Clamp(ShadowReceiverBias, 0.0f, 1.0f);
}

//=============================================================================
// ComputeTransitionSize - FProjectedShadowInfo::ComputeTransitionSize (not exported)
// SoftTransitionScale = 1 / ComputeTransitionSize()
//=============================================================================

float NPRLightRenderingUtils::ComputeTransitionSize(const FProjectedShadowInfo* ShadowInfo)
{
	static const TConsoleVariableData<float>* CVarCSMShadowDepthBias = IConsoleManager::Get().FindTConsoleVariableDataFloat(TEXT("r.Shadow.CSMDepthBias"));
	static const TConsoleVariableData<float>* CVarShadowTransitionScale = IConsoleManager::Get().FindTConsoleVariableDataFloat(TEXT("r.Shadow.TransitionScale"));
	static const TConsoleVariableData<float>* CVarSpotLightShadowTransitionScale = IConsoleManager::Get().FindTConsoleVariableDataFloat(TEXT("r.Shadow.SpotLightTransitionScale"));

	const FLightSceneProxy* Proxy = ShadowInfo->GetLightSceneInfo().Proxy;
	const ELightComponentType LightType = (ELightComponentType)Proxy->GetLightType();
	const bool bIsWholeScenePointLightShadow = ShadowInfo->bWholeSceneShadow && (LightType == LightType_Point || LightType == LightType_Rect);
	const bool bIsWholeSceneDirectionalShadow = ShadowInfo->bWholeSceneShadow && ShadowInfo->CascadeSettings.ShadowSplitIndex >= 0 && ShadowInfo->bDirectionalLight;

	// Same branches and order as the engine
	const float ScaleTransitionSize = 2.0f * Proxy->GetUserShadowBias() / (ShadowInfo->bDirectionalLight
		? GetEngineCVarOnRenderThread(CVarShadowTransitionScale, 60.0f)
		: GetEngineCVarOnRenderThread(CVarSpotLightShadowTransitionScale, 60.0f));

	float TransitionSize = 1.0f;
	if (bIsWholeScenePointLightShadow)
	{
		TransitionSize = ScaleTransitionSize;
	}
	else if (bIsWholeSceneDirectionalShadow)
	{
		// The z range is adjusted, so adjust here as well
		const float DepthRange = ShadowInfo->MaxSubjectZ - ShadowInfo->MinSubjectZ;
		if (DepthRange > KINDA_SMALL_NUMBER)
		{
			const float WorldSpaceTexelScale = ShadowInfo->ShadowBounds.W / ShadowInfo->ResolutionX;
			TransitionSize = GetEngineCVarOnRenderThread(CVarCSMShadowDepthBias, 10.0f) / DepthRange
				* WorldSpaceTexelScale * Proxy->GetUserShadowBias();
		}
	}
	else if (ShadowInfo->bPreShadow)
	{
		// Preshadows don't have self shadowing
		TransitionSize = 0.0f;
	}
	else
	{
		// Spot and per-object shadows
		TransitionSize = ScaleTransitionSize;
	}

	// Keep 1 / TransitionSize finite
	const float MinTransitionSize = 0.00001f;
	return FMath::Max(TransitionSize, MinTransitionSize);
}
