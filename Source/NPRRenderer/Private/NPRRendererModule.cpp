#include "NPRRendererModule.h"
#include "NPRSceneViewExtension.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"
#include "ShaderCore.h"
#include "Misc/CoreDelegates.h"
#include "HAL/IConsoleManager.h"
#include "RenderUtils.h"  // Substrate::IsSubstrateEnabled
#include "Misc/MessageDialog.h"

#if WITH_EDITOR
#include "NPRMaterialFunctionFactory.h"
#include "ToolMenus.h"
#endif

#define LOCTEXT_NAMESPACE "FNPRRendererModule"

DEFINE_LOG_CATEGORY(LogNPRRenderer);

void FNPRRendererModule::StartupModule()
{
	// Register shader directory
	FString PluginShaderDir = FPaths::Combine(
		IPluginManager::Get().FindPlugin(TEXT("NPRRenderer"))->GetBaseDir(),
		TEXT("Shaders"));
	AddShaderSourceDirectoryMapping(TEXT("/Plugin/NPRRenderer"), PluginShaderDir);

	// Defer until engine is fully initialized
	FCoreDelegates::GetOnPostEngineInit().AddRaw(this, &FNPRRendererModule::OnPostEngineInit);

	SetupNPRConsoleVariables();
	ApplyNPRConsoleVariables(bNPREnabled);  // apply initial state (default: NPR on)

	UE_LOG(LogNPRRenderer, Log, TEXT("Module started"));
}

void FNPRRendererModule::OnPostEngineInit()
{
	// Register scene view extension
	if (!SceneViewExtension.IsValid())
	{
		SceneViewExtension = FSceneViewExtensions::NewExtension<FNPRSceneViewExtension>();
		UE_LOG(LogNPRRenderer, Log, TEXT("SceneViewExtension registered"));
	}

	// r.Substrate is read-only and set by the project settings, which apply after this module starts
	if (Substrate::IsSubstrateEnabled())
	{
		SetNPREnabled(false);
#if WITH_EDITOR
		if (GIsEditor && !IsRunningCommandlet())
		{
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("SubstrateEnabled",
				"NPR Renderer is off: Substrate is enabled.\n\n"
				"NPR needs the legacy GBuffer. Turn off Substrate (Project Settings > Rendering) and restart the editor."),
				LOCTEXT("SubstrateEnabledTitle", "NPR Renderer"));
		}
#endif
	}

#if WITH_EDITOR
	// Factory handles Asset Registry wait + file existence check internally
	FNPRMaterialFunctionFactory::EnsureExists();
	if (GIsEditor)
	{
		UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateStatic(&FNPRMaterialFunctionFactory::RegisterMenus));
	}
#endif
}

void FNPRRendererModule::ShutdownModule()
{
	ApplyNPRConsoleVariables(false);  // restore engine CVars on unload

	// Unregister our console commands — they capture `this` and must not outlive the module.
	for (IConsoleObject* Command : NPRConsoleCommands)
	{
		IConsoleManager::Get().UnregisterConsoleObject(Command);
	}
	NPRConsoleCommands.Reset();

	FCoreDelegates::GetOnPostEngineInit().RemoveAll(this);
#if WITH_EDITOR
	if (UToolMenus* ToolMenus = UToolMenus::TryGet())
	{
		ToolMenus->UnregisterOwnerByName(TEXT("NPRRenderer"));
	}
#endif
	SceneViewExtension.Reset();
	UE_LOG(LogNPRRenderer, Log, TEXT("Module shutdown"));
}

// NPR console-variable overrides, applied/stripped together by ApplyNPRConsoleVariables().
//   r.shadow.ShadowMapsRenderEarly : the NPR light passes read the shadow maps after the base pass
//   r.Shadow.Virtual.Enable        : VSM unsupported by the NPR shadow path
//   r.Visibility.LocalLightPrimitiveInteraction : default 2 skips local light-primitive interactions when
//                                    MegaLights is enabled for the project, leaving point/spot shadow maps
//                                    without casters. NPR disables MegaLights, so force them on.
static const TCHAR* const GNPRConsoleVarNames[] =
{
	TEXT("r.shadow.ShadowMapsRenderEarly"),
	TEXT("r.Shadow.Virtual.Enable"),
	TEXT("r.Visibility.LocalLightPrimitiveInteraction"),
};
static const TCHAR* const GNPRConsoleVarValues[] =
{
	TEXT("1"),
	TEXT("0"),
	TEXT("1"),
};
static_assert(UE_ARRAY_COUNT(GNPRConsoleVarNames) == UE_ARRAY_COUNT(GNPRConsoleVarValues), "NPR cvar name/value count mismatch");

void FNPRRendererModule::ApplyNPRConsoleVariables(bool bEnable)
{
	for (int32 i = 0; i < UE_ARRAY_COUNT(GNPRConsoleVarNames); ++i)
	{
		IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(GNPRConsoleVarNames[i]);
		if (!CVar)
		{
			continue;
		}
		if (bEnable)
		{
			CVar->Set(GNPRConsoleVarValues[i], ECVF_SetByCode);
		}
		else
		{
			// Strip our code override; the CVar reverts to its prior config/default value (UE tracks
			// per-priority history on every Set, so Unset(ECVF_SetByCode) restores it).
			CVar->Unset(ECVF_SetByCode);
		}
	}
}

void FNPRRendererModule::SetupNPRConsoleVariables()
{
	if (NPRConsoleCommands.Num() > 0)
	{
		return;  // already registered (guard against double-register on reload)
	}

	NPRConsoleCommands.Add(IConsoleManager::Get().RegisterConsoleCommand(
		TEXT("r.NPR.Toggle"), TEXT("Toggle NPR rendering on/off"),
		FConsoleCommandDelegate::CreateLambda([this]()
		{
			SetNPREnabled(!bNPREnabled);
			UE_LOG(LogNPRRenderer, Log, TEXT("NPR %s"), bNPREnabled ? TEXT("Enabled") : TEXT("Disabled"));
		}), ECVF_Default));

	NPRConsoleCommands.Add(IConsoleManager::Get().RegisterConsoleCommand(
		TEXT("r.NPR.On"), TEXT("Enable NPR rendering"),
		FConsoleCommandDelegate::CreateLambda([this]()
		{
			SetNPREnabled(true);
			UE_LOG(LogNPRRenderer, Log, TEXT("NPR %s"), bNPREnabled ? TEXT("Enabled") : TEXT("Disabled"));
		}), ECVF_Default));

	NPRConsoleCommands.Add(IConsoleManager::Get().RegisterConsoleCommand(
		TEXT("r.NPR.Off"), TEXT("Disable NPR rendering"),
		FConsoleCommandDelegate::CreateLambda([this]()
		{
			SetNPREnabled(false);
			UE_LOG(LogNPRRenderer, Log, TEXT("NPR Disabled"));
		}), ECVF_Default));
}

void FNPRRendererModule::SetNPREnabled(bool bEnabled)
{
	// Substrate converts Preintegrated Skin to a slab, which keeps no NPR shadow color or parameters
	if (bEnabled && Substrate::IsSubstrateEnabled())
	{
		UE_LOG(LogNPRRenderer, Error, TEXT("NPR stays off: Substrate is enabled (r.Substrate)"));
		bEnabled = false;
	}

	bNPREnabled = bEnabled;
	ApplyNPRConsoleVariables(bEnabled);  // apply overrides on, or revert them off
	if (SceneViewExtension.IsValid())
	{
		SceneViewExtension->SetEnabled(bEnabled);
	}
}

#undef LOCTEXT_NAMESPACE

IMPLEMENT_MODULE(FNPRRendererModule, NPRRenderer)
