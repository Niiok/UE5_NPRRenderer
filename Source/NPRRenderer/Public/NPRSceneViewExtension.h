#pragma once

#include "CoreMinimal.h"
#include "SceneViewExtension.h"
#include "RenderGraph.h"
#include "RenderGraphDefinitions.h"
#include "SceneTextureParameters.h"

class FNPRSceneViewExtension : public FSceneViewExtensionBase
{
public:
	FNPRSceneViewExtension(const FAutoRegister& AutoRegister);
	
	void SetEnabled(bool bInEnabled) { bEnabled = bInEnabled; }
	bool IsEnabled() const { return bEnabled; }
	
	//~ ISceneViewExtension interface
	virtual void SetupViewFamily(FSceneViewFamily& InViewFamily) override;
	virtual void SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView) override;
	virtual void PreRenderView_RenderThread(FRDGBuilder& GraphBuilder, FSceneView& InView) override;

	//=========================================================================
	// PC Deferred Hook (RDG-based)
	// Note: Mobile uses same renderer (SVE cannot disable mobile path)
	//=========================================================================
	virtual void PostRenderBasePassDeferred_RenderThread(
		FRDGBuilder& GraphBuilder, 
		FSceneView& InView, 
		const FRenderTargetBindingSlots& RenderTargets, 
		TRDGUniformBufferRef<FSceneTextureUniformParameters> SceneTextures) override;

private:
	bool bEnabled = true;

	void SetupNPRShowFlags(FEngineShowFlags& ShowFlags);
};
