// NPR Material Function Factory Implementation

#include "NPRMaterialFunctionFactory.h"

#if WITH_EDITOR

#include "Materials/MaterialFunction.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionOneMinus.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionGetMaterialAttributes.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/Material.h"
#include "MaterialShared.h"
#include "MaterialEditingLibrary.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "Misc/PackageName.h"
#include "HAL/FileManager.h"
#include "ScopedTransaction.h"
#include "Algo/AllOf.h"
#include "ToolMenus.h"
#include "ContentBrowserMenuContexts.h"
#include "Framework/Notifications/NotificationManager.h"
#include "Widgets/Notifications/SNotificationList.h"

#define LOCTEXT_NAMESPACE "NPRMaterialFunctionFactory"

// ─────────────────────────────────────────────────────────────────────────────
// Path helpers (single source of truth)
// ─────────────────────────────────────────────────────────────────────────────

static const FString EncodeName = TEXT("MF_NPR_Encode");
static const FString EncodeAttributesName = TEXT("MF_NPR_EncodeAttributes");

const FString& FNPRMaterialFunctionFactory::PackagePath()
{
    static const FString Path = TEXT("/Game/NPR/MaterialFunctions");
    return Path;
}

FString FNPRMaterialFunctionFactory::PackageFileName(const FString& AssetName)
{
    const FString FullPath = PackagePath() / AssetName;
    const FString PkgName  = FPackageName::ObjectPathToPackageName(FullPath);
    return FPackageName::LongPackageNameToFilename(PkgName, FPackageName::GetAssetPackageExtension());
}

UMaterialFunction* FNPRMaterialFunctionFactory::LoadOrCreate(const FString& AssetName)
{
    const FString ObjectPath = PackagePath() / AssetName + TEXT(".") + AssetName;
    UMaterialFunction* Function = LoadObject<UMaterialFunction>(nullptr, *ObjectPath, nullptr, LOAD_NoWarn);
    return Function ? Function : CreateFunction(AssetName, false);
}

// ─────────────────────────────────────────────────────────────────────────────
// Public API
// ─────────────────────────────────────────────────────────────────────────────

void FNPRMaterialFunctionFactory::EnsureExists()
{
    check(IsInGameThread());

    // Asset Registry가 아직 로딩 중이면 완료 후 재시도
    FAssetRegistryModule& AR = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
    if (AR.Get().IsLoadingAssets())
    {
        AR.Get().OnFilesLoaded().AddLambda([]() { EnsureExists(); });
        return;
    }

    CreateNPREncodeFunction(false);
    CreateNPREncodeAttributesFunction(false);
}

UMaterialFunction* FNPRMaterialFunctionFactory::CreateNPREncodeFunction(bool bForceRecreate)
{
    return CreateFunction(EncodeName, bForceRecreate);
}

UMaterialFunction* FNPRMaterialFunctionFactory::CreateNPREncodeAttributesFunction(bool bForceRecreate)
{
    return CreateFunction(EncodeAttributesName, bForceRecreate);
}

UMaterialFunction* FNPRMaterialFunctionFactory::CreateFunction(const FString& AssetName, bool bForceRecreate)
{
    const FString FileName = PackageFileName(AssetName);

    if (FPaths::FileExists(FileName) && !bForceRecreate)
    {
        // 파일이 있으면 건드리지 않는다. Material이 직접 참조하면 됨.
        return nullptr;
    }

    return BuildAndSave(AssetName, FileName);
}

// ─────────────────────────────────────────────────────────────────────────────
// Set up materials
// ─────────────────────────────────────────────────────────────────────────────

// NPR shades only Preintegrated Skin; a shading model per pixel is left to the material
static bool IsShadingModelSet(const UMaterial* Material)
{
    return Material->IsShadingModelFromMaterialExpression() || Material->GetShadingModels().HasOnlyShadingModel(MSM_PreintegratedSkin);
}

// Sets the shading model, recompiles and returns the result line
static FText FinishSetUp(UMaterial* Material, const FText& Name, bool bInsert, TArray<FText>& Notes)
{
    if (Material->IsShadingModelFromMaterialExpression())
    {
        Notes.Add(LOCTEXT("ShadingModelKept", "shading model from material expression kept"));
    }
    else
    {
        Material->SetShadingModel(MSM_PreintegratedSkin);
    }

    UMaterialEditingLibrary::RecompileMaterial(Material);
    UMaterialEditingLibrary::RefreshMaterialEditor(Material);

    const FText Done = bInsert ? LOCTEXT("Inserted", "inserted") : LOCTEXT("Updated", "updated");
    Notes.Insert(Done, 0);
    return FText::Format(LOCTEXT("Result", "{0}: {1}"), Name, FText::Join(FText::FromString(TEXT(", ")), Notes));
}

// Material Attributes: the call goes right before the output node, after any blending, which would mix encoded values
static FText SetUpAttributesMaterial(UMaterial* Material, UMaterialFunction* Function, const FText& Name)
{
    static const FString PinName = TEXT("Material Attributes");
    const FExpressionInput& Attributes = *Material->GetExpressionInputForProperty(MP_MaterialAttributes);
    const UMaterialExpressionMaterialFunctionCall* Connected = Cast<UMaterialExpressionMaterialFunctionCall>(Attributes.Expression);
    const bool bCallSetUp = Connected && Connected->MaterialFunction == Function;
    if (bCallSetUp && IsShadingModelSet(Material))
    {
        return FText::Format(LOCTEXT("UpToDate", "{0}: up to date"), Name);
    }

    FScopedTransaction Transaction(LOCTEXT("SetUpTransaction", "Set Up NPR Material"));
    Material->Modify();

    if (!bCallSetUp)
    {
        UMaterialExpressionMaterialFunctionCall* Call = CastChecked<UMaterialExpressionMaterialFunctionCall>(
            UMaterialEditingLibrary::CreateMaterialExpression(Material, UMaterialExpressionMaterialFunctionCall::StaticClass(),
                Material->EditorX - 300, Material->EditorY));
        Call->SetMaterialFunction(Function);

        FFunctionExpressionInput* Input = Call->FunctionInputs.FindByPredicate(
            [](const FFunctionExpressionInput& In) { return In.ExpressionInput->InputName == *PinName; });
        check(Input);
        const FName InputName = Input->Input.InputName;
        Input->Input = Attributes;
        Input->Input.InputName = InputName;
        UMaterialEditingLibrary::ConnectMaterialProperty(Call, PinName, MP_MaterialAttributes);
    }

    TArray<FText> Notes;
    return FinishSetUp(Material, Name, !bCallSetUp, Notes);
}

static FText SetUpMaterial(UMaterial* Material, UMaterialFunction* Function)
{
    const FText Name = FText::FromString(Material->GetName());

    // The function's output for each material input, in the output node's order, and the function's input that
    // takes what was connected
    struct FPin { EMaterialProperty Property; const TCHAR* Output; const TCHAR* Input; };
    static const FPin Pins[] = {
        { MP_Metallic,        TEXT("Metallic"),         TEXT("Metallic") },
        { MP_Specular,        TEXT("Specular"),         TEXT("Specular") },
        { MP_Roughness,       TEXT("Roughness"),        TEXT("Roughness") },
        { MP_Opacity,         TEXT("Opacity"),          nullptr },  // the shadow tint now: an Opacity has nowhere to go
        { MP_SubsurfaceColor, TEXT("Subsurface Color"), TEXT("NPR_ShadowColor") },
    };

    // A call to the function already connected to the output node is updated: the pins it is not connected to yet
    // (outputs added to the function since) are set up as on insertion
    UMaterialExpressionMaterialFunctionCall* Call = nullptr;
    for (const FPin& Pin : Pins)
    {
        UMaterialExpressionMaterialFunctionCall* Connected =
            Cast<UMaterialExpressionMaterialFunctionCall>(Material->GetExpressionInputForProperty(Pin.Property)->Expression);
        if (Connected && Connected->MaterialFunction == Function)
        {
            Call = Connected;
            break;
        }
    }

    auto IsSetUp = [Material, &Call](const FPin& Pin)
    {
        const FExpressionInput& Connected = *Material->GetExpressionInputForProperty(Pin.Property);
        return Call && Connected.Expression == Call && Call->Outputs.IsValidIndex(Connected.OutputIndex)
            && Call->Outputs[Connected.OutputIndex].OutputName == Pin.Output;
    };

    if (IsShadingModelSet(Material) && Algo::AllOf(Pins, IsSetUp))
    {
        return FText::Format(LOCTEXT("UpToDate", "{0}: up to date"), Name);
    }

    FScopedTransaction Transaction(LOCTEXT("SetUpTransaction", "Set Up NPR Material"));
    Material->Modify();

    const bool bInsert = !Call;
    if (bInsert)
    {
        Call = CastChecked<UMaterialExpressionMaterialFunctionCall>(
            UMaterialEditingLibrary::CreateMaterialExpression(Material, UMaterialExpressionMaterialFunctionCall::StaticClass(),
                Material->EditorX - 300, Material->EditorY));
        Call->SetMaterialFunction(Function);
    }
    else
    {
        Call->Modify();
    }

    TArray<FText> Notes;
    for (const FPin& Pin : Pins)
    {
        if (IsSetUp(Pin))
        {
            continue;
        }

        const FExpressionInput& Connected = *Material->GetExpressionInputForProperty(Pin.Property);
        if (Connected.Expression && Connected.Expression != Call)
        {
            FFunctionExpressionInput* Input = Pin.Input ? Call->FunctionInputs.FindByPredicate(
                [&Pin](const FFunctionExpressionInput& In) { return In.ExpressionInput->InputName == Pin.Input; }) : nullptr;
            if (!Input)
            {
                Notes.Add(LOCTEXT("OpacityDisconnected", "Opacity disconnected (now the shadow tint)"));
            }
            else if (Input->Input.Expression)
            {
                Notes.Add(FText::Format(LOCTEXT("InputKept", "{0} disconnected, the function's {1} kept"),
                    FText::FromString(Pin.Output), FText::FromString(Pin.Input)));
            }
            else
            {
                const FName InputName = Input->Input.InputName;
                Input->Input = Connected;
                Input->Input.InputName = InputName;
            }
        }
        UMaterialEditingLibrary::ConnectMaterialProperty(Call, Pin.Output, Pin.Property);
    }

    return FinishSetUp(Material, Name, bInsert, Notes);
}

TArray<FText> FNPRMaterialFunctionFactory::SetUpMaterials(const TArray<UMaterial*>& Materials)
{
    TArray<FText> Results;
    for (UMaterial* Material : Materials)
    {
        const FText Name = FText::FromString(Material->GetName());

        // Translucency is lit by the engine, not by NPR
        if (IsTranslucentBlendMode(*Material))
        {
            Results.Add(FText::Format(LOCTEXT("SkipTranslucent", "{0}: skipped, translucent"), Name));
            continue;
        }

        const FString& FunctionName = Material->bUseMaterialAttributes ? EncodeAttributesName : EncodeName;
        UMaterialFunction* Function = LoadOrCreate(FunctionName);
        if (!Function)
        {
            Results.Add(FText::Format(LOCTEXT("NoFunction", "{0}: {1} could not be loaded or generated"), Name,
                FText::FromString(FunctionName)));
        }
        else
        {
            Results.Add(Material->bUseMaterialAttributes ? SetUpAttributesMaterial(Material, Function, Name)
                : SetUpMaterial(Material, Function));
        }
    }
    return Results;
}

void FNPRMaterialFunctionFactory::RegisterMenus()
{
    FToolMenuOwnerScoped OwnerScoped(TEXT("NPRRenderer"));
    UToolMenu* Menu = UE::ContentBrowser::ExtendToolMenu_AssetContextMenu(UMaterial::StaticClass());
    FToolMenuSection& Section = Menu->FindOrAddSection("GetAssetActions");

    FToolUIAction Action;
    Action.ExecuteAction = FToolMenuExecuteAction::CreateLambda([](const FToolMenuContext& MenuContext)
    {
        const UContentBrowserAssetContextMenuContext* Context = UContentBrowserAssetContextMenuContext::FindContextWithAssets(MenuContext);
        if (!Context)
        {
            return;
        }

        const TArray<FText> Results = SetUpMaterials(Context->LoadSelectedObjects<UMaterial>());
        FNotificationInfo Info(LOCTEXT("SetUpDone", "NPR: Set Up Material"));
        Info.SubText = FText::Join(FText::FromString(TEXT("\n")), Results);
        Info.ExpireDuration = 6.0f;
        FSlateNotificationManager::Get().AddNotification(Info);
    });

    Section.AddMenuEntry("NPRSetUpMaterial",
        LOCTEXT("SetUpLabel", "NPR: Set Up Material"),
        LOCTEXT("SetUpTooltip", "Inserts MF_NPR_Encode (MF_NPR_EncodeAttributes for Material Attributes) before the output node, or updates the call already there, and sets the shading model to Preintegrated Skin."),
        FSlateIcon(), Action);
}

// ─────────────────────────────────────────────────────────────────────────────
// Build & Save
// ─────────────────────────────────────────────────────────────────────────────

UMaterialFunction* FNPRMaterialFunctionFactory::BuildAndSave(const FString& AssetName, const FString& FileName)
{
    const FString FullPath   = PackagePath() / AssetName;
    const FString PkgName    = FPackageName::ObjectPathToPackageName(FullPath);

    UE_LOG(LogTemp, Log, TEXT("NPR: Creating %s"), *FullPath);

    UPackage* Package = CreatePackage(*PkgName);
    if (!Package) { UE_LOG(LogTemp, Error, TEXT("NPR: CreatePackage failed")); return nullptr; }

    UMaterialFunction* MF = NewObject<UMaterialFunction>(Package, *AssetName, RF_Public | RF_Standalone | RF_Transactional);
    if (!MF)      { UE_LOG(LogTemp, Error, TEXT("NPR: NewObject failed"));     return nullptr; }

    MF->bExposeToLibrary = true;
    MF->LibraryCategoriesText.Add(FText::FromString(TEXT("NPR")));

    if (AssetName == EncodeAttributesName)
    {
        MF->Description = TEXT("MF_NPR_Encode for Material Attributes. Place it right before the output node: blending encoded values breaks them.");
        if (!CreateAttributesNodes(MF))
        {
            UE_LOG(LogTemp, Error, TEXT("NPR: %s could not be loaded or generated"), *EncodeName);
            return nullptr;
        }
    }
    else
    {
        MF->Description = TEXT("PBR (M/S/R) + NPR 파라미터를 4+4 bit으로 인코딩하고, 그림자 색과 틴트를 Subsurface Color와 Opacity로 내보냅니다.");
        TArray<UMaterialExpressionFunctionInput*> Inputs;
        CreateInputNodes(MF, Inputs);
        UMaterialExpressionCustom* CustomNode = CreateCustomNode(MF, Inputs);
        CreateOutputNodes(MF, CustomNode, Inputs);
    }

    // 디렉토리 생성
    const FString Dir = FPaths::GetPath(FileName);
    if (!IFileManager::Get().DirectoryExists(*Dir))
    {
        IFileManager::Get().MakeDirectory(*Dir, true);
    }

    Package->MarkPackageDirty();

    FSavePackageArgs Args;
    Args.TopLevelFlags = RF_Public | RF_Standalone;
    Args.SaveFlags     = SAVE_NoError;

    if (UPackage::SavePackage(Package, MF, *FileName, Args))
    {
        FAssetRegistryModule::AssetCreated(MF);
        UE_LOG(LogTemp, Log, TEXT("NPR: Saved to %s"), *FileName);
    }
    else
    {
        UE_LOG(LogTemp, Warning, TEXT("NPR: Save failed: %s"), *FileName);
    }

    return MF;
}

// ─────────────────────────────────────────────────────────────────────────────
// Node builders
// ─────────────────────────────────────────────────────────────────────────────

static UMaterialExpressionFunctionInput* FindInput(const TArray<UMaterialExpressionFunctionInput*>& Inputs, FName Name)
{
    UMaterialExpressionFunctionInput* const* Found = Inputs.FindByPredicate(
        [Name](const UMaterialExpressionFunctionInput* Input) { return Input->InputName == Name; });
    check(Found);
    return *Found;
}

// Material function calls keep their connections by the Id of each function input and output. The engine gives a
// node without one a new random Id on every load, so they are set here from the name and saved: the same in every
// project and when the function is generated again.
static FGuid MakeFunctionPinId(FName Name, bool bOutput)
{
    return FGuid::NewDeterministicGuid(Name.ToString(), bOutput ? 1 : 0);
}

struct FNPRInputDef { const TCHAR* Name; const TCHAR* Desc; EFunctionInputType Type; float Default; };

// NPR defaults are exact 4-bit levels (k / 15): the encoding rounds x * 15
static const FNPRInputDef GEncodeInputs[] = {
    { TEXT("Metallic"),            TEXT("PBR Metallic (0~1)"),                                 FunctionInput_Scalar,  0.0f },
    { TEXT("Specular"),            TEXT("PBR Specular (0~1)"),                                 FunctionInput_Scalar,  0.5f },
    { TEXT("Roughness"),           TEXT("PBR Roughness (0~1)"),                                FunctionInput_Scalar,  0.5f },
    { TEXT("NPR_ShadowColor"),     TEXT("NPR Shadow Color (the shadow tint's color)"),         FunctionInput_Vector3, 0.0f },
    { TEXT("NPR_ShadowTint"),      TEXT("NPR Shadow Tint (0: plain shadow, 1: shadow color as is)"), FunctionInput_Scalar, 0.0f },
    { TEXT("NPR_ShadowThreshold"), TEXT("NPR Shadow Threshold (0~1)"),                         FunctionInput_Scalar,  8.0f / 15.0f },
    { TEXT("NPR_ShadowSoftness"),  TEXT("NPR Shadow Softness (0~1)"),                          FunctionInput_Scalar,  2.0f / 15.0f },
    { TEXT("NPR_Reserved"),        TEXT("Reserved: encoded in Specular, not read by the renderer"), FunctionInput_Scalar, 0.0f },
};

static UMaterialExpressionFunctionInput* AddInput(UMaterialFunction* MF, const FNPRInputDef& Def, int32 Index)
{
    UMaterialExpressionFunctionInput* Node = NewObject<UMaterialExpressionFunctionInput>(MF);
    Node->InputName                 = Def.Name;
    Node->Id                        = MakeFunctionPinId(Def.Name, false);
    Node->Description               = Def.Desc;
    Node->InputType                 = Def.Type;
    Node->PreviewValue              = FVector4f(Def.Default, 0, 0, 0);
    Node->bUsePreviewValueAsDefault = true;
    Node->SortPriority              = Index;
    Node->MaterialExpressionEditorX = -400;
    Node->MaterialExpressionEditorY = Index * 100;
    MF->GetExpressionCollection().AddExpression(Node);
    return Node;
}

static UMaterialExpressionFunctionOutput* AddOutput(UMaterialFunction* MF, FName Name, const TCHAR* Desc, int32 Index,
    UMaterialExpression* Source, int32 SourceOutput, float X, float Y)
{
    UMaterialExpressionFunctionOutput* Out = NewObject<UMaterialExpressionFunctionOutput>(MF);
    Out->OutputName  = Name;
    Out->Id          = MakeFunctionPinId(Name, true);
    Out->Description = Desc;
    Out->SortPriority = Index;
    Out->MaterialExpressionEditorX = X;
    Out->MaterialExpressionEditorY = Y;
    Out->A.Connect(SourceOutput, Source);
    MF->GetExpressionCollection().AddExpression(Out);
    return Out;
}

void FNPRMaterialFunctionFactory::CreateInputNodes(UMaterialFunction* MF,
    TArray<UMaterialExpressionFunctionInput*>& OutInputs)
{
    for (int32 i = 0; i < UE_ARRAY_COUNT(GEncodeInputs); ++i)
    {
        OutInputs.Add(AddInput(MF, GEncodeInputs[i], i));
    }
}

UMaterialExpressionCustom* FNPRMaterialFunctionFactory::CreateCustomNode(
    UMaterialFunction* MF,
    const TArray<UMaterialExpressionFunctionInput*>& Inputs)
{
    UMaterialExpressionCustom* Node = NewObject<UMaterialExpressionCustom>(MF);
    Node->Code        = TEXT("return EncodeNPR_MSR(Metallic, Specular, Roughness, NPR_ShadowThreshold, NPR_Reserved, NPR_ShadowSoftness);");
    Node->OutputType  = CMOT_Float3;
    Node->Description = TEXT("NPR 4+4 Bit Encoder");
    Node->IncludeFilePaths.Add(TEXT("/Plugin/NPRRenderer/Public/NPREncoding.ush"));
    Node->MaterialExpressionEditorX = 0;
    Node->MaterialExpressionEditorY = 200;

    const FName Names[] = {
        TEXT("Metallic"), TEXT("Specular"), TEXT("Roughness"),
        TEXT("NPR_ShadowThreshold"), TEXT("NPR_Reserved"), TEXT("NPR_ShadowSoftness")
    };

    Node->Inputs.Empty();
    for (const FName Name : Names)
    {
        FCustomInput& CI = Node->Inputs.AddDefaulted_GetRef();
        CI.InputName = Name;
        CI.Input.Connect(0, FindInput(Inputs, Name));
    }

    MF->GetExpressionCollection().AddExpression(Node);
    return Node;
}

// Outputs for the material's inputs, in the order of the material output node's pins: the encoded M/S/R,
// 1 - the shadow tint as the Opacity (the renderer reads the tint presence as 1 - Opacity, so an unconnected
// Opacity of 1 is no tint) and the shadow color as the Subsurface Color
void FNPRMaterialFunctionFactory::CreateOutputNodes(UMaterialFunction* MF,
    UMaterialExpressionCustom* CustomNode, const TArray<UMaterialExpressionFunctionInput*>& Inputs)
{
    auto AddMask = [MF, CustomNode](bool R, bool G, bool B, float Y)
    {
        UMaterialExpressionComponentMask* Mask = NewObject<UMaterialExpressionComponentMask>(MF);
        Mask->R = R; Mask->G = G; Mask->B = B; Mask->A = false;
        Mask->MaterialExpressionEditorX = 200;
        Mask->MaterialExpressionEditorY = Y;
        Mask->Input.Connect(0, CustomNode);
        MF->GetExpressionCollection().AddExpression(Mask);
        return Mask;
    };

    UMaterialExpressionOneMinus* Opacity = NewObject<UMaterialExpressionOneMinus>(MF);
    Opacity->MaterialExpressionEditorX = 200;
    Opacity->MaterialExpressionEditorY = 400.f;
    Opacity->Input.Connect(0, FindInput(Inputs, TEXT("NPR_ShadowTint")));
    MF->GetExpressionCollection().AddExpression(Opacity);

    struct FDef { FName Name; FString Desc; UMaterialExpression* Source; float Y; };
    const TArray<FDef> Defs = {
        { TEXT("Metallic"),         TEXT("Encoded Metallic"),               AddMask(true,  false, false, 100.f), 100.f },
        { TEXT("Specular"),         TEXT("Encoded Specular"),               AddMask(false, true,  false, 200.f), 200.f },
        { TEXT("Roughness"),        TEXT("Encoded Roughness"),              AddMask(false, false, true,  300.f), 300.f },
        { TEXT("Opacity"),          TEXT("1 - the shadow tint"),            Opacity,                             400.f },
        { TEXT("Subsurface Color"), TEXT("The shadow color"),               FindInput(Inputs, TEXT("NPR_ShadowColor")), 500.f },
    };

    for (int32 i = 0; i < Defs.Num(); ++i)
    {
        AddOutput(MF, Defs[i].Name, *Defs[i].Desc, i, Defs[i].Source, 0, 400, Defs[i].Y);
    }
}

// Material Attributes in → MF_NPR_Encode on its Metallic/Specular/Roughness → the same attributes with the
// function's outputs set. Calls MF_NPR_Encode, so the encoding lives in one place.
bool FNPRMaterialFunctionFactory::CreateAttributesNodes(UMaterialFunction* MF)
{
    UMaterialFunction* Encode = LoadOrCreate(EncodeName);
    if (!Encode)
    {
        return false;
    }

    // Inputs: the attributes, then MF_NPR_Encode's NPR inputs but the reserved one
    static const FNPRInputDef AttributesDef =
        { TEXT("Material Attributes"), TEXT("The material's attributes, after any blending"), FunctionInput_MaterialAttributes, 0.0f };
    UMaterialExpressionFunctionInput* AttributesIn = AddInput(MF, AttributesDef, 0);
    TArray<UMaterialExpressionFunctionInput*> NPRInputs;
    for (const FNPRInputDef& Def : GEncodeInputs)
    {
        if (FCString::Strncmp(Def.Name, TEXT("NPR_"), 4) == 0 && FCString::Strcmp(Def.Name, TEXT("NPR_Reserved")) != 0)
        {
            NPRInputs.Add(AddInput(MF, Def, NPRInputs.Num() + 1));
        }
    }

    UMaterialExpressionGetMaterialAttributes* Get = NewObject<UMaterialExpressionGetMaterialAttributes>(MF);
    Get->MaterialExpressionEditorX = -100;
    Get->MaterialExpressionEditorY = 0;
    Get->MaterialAttributes.Connect(0, AttributesIn);
    MF->GetExpressionCollection().AddExpression(Get);

    UMaterialExpressionMaterialFunctionCall* Call = NewObject<UMaterialExpressionMaterialFunctionCall>(MF);
    Call->MaterialExpressionEditorX = 150;
    Call->MaterialExpressionEditorY = 100;
    Call->SetMaterialFunction(Encode);
    MF->GetExpressionCollection().AddExpression(Call);

    auto ConnectCallInput = [Call](FName Name, UMaterialExpression* Source, int32 SourceOutput)
    {
        FFunctionExpressionInput* In = Call->FunctionInputs.FindByPredicate(
            [Name](const FFunctionExpressionInput& Input) { return Input.ExpressionInput->InputName == Name; });
        check(In);
        In->Input.Connect(SourceOutput, Source);
    };
    struct FPin { EMaterialProperty Property; const TCHAR* Name; };
    for (const FPin& Pin : { FPin{ MP_Metallic, TEXT("Metallic") }, FPin{ MP_Specular, TEXT("Specular") }, FPin{ MP_Roughness, TEXT("Roughness") } })
    {
        ConnectCallInput(Pin.Name, Get, Get->CreateOrGetOutputAttribute(Pin.Property));
    }
    for (UMaterialExpressionFunctionInput* Input : NPRInputs)
    {
        ConnectCallInput(Input->InputName, Input, 0);
    }

    UMaterialExpressionSetMaterialAttributes* Set = NewObject<UMaterialExpressionSetMaterialAttributes>(MF);
    Set->MaterialExpressionEditorX = 450;
    Set->MaterialExpressionEditorY = 0;
    Set->Inputs[0].Connect(0, AttributesIn);
    MF->GetExpressionCollection().AddExpression(Set);

    for (const FPin& Pin : { FPin{ MP_Metallic, TEXT("Metallic") }, FPin{ MP_Specular, TEXT("Specular") }, FPin{ MP_Roughness, TEXT("Roughness") },
        FPin{ MP_Opacity, TEXT("Opacity") }, FPin{ MP_SubsurfaceColor, TEXT("Subsurface Color") } })
    {
        const int32 OutputIndex = Call->Outputs.IndexOfByPredicate(
            [&Pin](const FExpressionOutput& Output) { return Output.OutputName == Pin.Name; });
        check(OutputIndex != INDEX_NONE);
        Set->ConnectInputAttribute(Pin.Property, Call, OutputIndex);
    }

    AddOutput(MF, TEXT("Material Attributes"), TEXT("The attributes with NPR encoded"), 0, Set, 0, 700, 0);
    return true;
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
