#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR

class UMaterial;
class UMaterialFunction;
class UMaterialExpressionFunctionInput;
class UMaterialExpressionCustom;

class NPRRENDERER_API FNPRMaterialFunctionFactory
{
public:
    /**
     * Asset Registry가 준비된 후 호출하면 됨.
     * - 파일이 없으면 생성·저장
     * - 파일이 있으면 아무것도 하지 않음 (Material 참조 보존)
     */
    static void EnsureExists();

    /** bForceRecreate=true 이면 기존 파일을 덮어쓰고 재생성 */
    static UMaterialFunction* CreateNPREncodeFunction(bool bForceRecreate = false);

    /** MF_NPR_Encode for Material Attributes: calls MF_NPR_Encode. bForceRecreate as above */
    static UMaterialFunction* CreateNPREncodeAttributesFunction(bool bForceRecreate = false);

    /**
     * Inserts a call to the function between each material's output node and the nodes connected to it, or updates
     * the call already there for outputs added since, and sets the shading model to Preintegrated Skin. Leaves the
     * materials dirty, unsaved. Returns one line per material.
     */
    static TArray<FText> SetUpMaterials(const TArray<UMaterial*>& Materials);

    /** Adds SetUpMaterials to the Content Browser's material context menu (editor only) */
    static void RegisterMenus();

private:
    static const FString& PackagePath();
    static FString PackageFileName(const FString& AssetName);
    static UMaterialFunction* LoadOrCreate(const FString& AssetName);

    static UMaterialFunction* CreateFunction(const FString& AssetName, bool bForceRecreate);
    static UMaterialFunction* BuildAndSave(const FString& AssetName, const FString& InPackageFileName);

    static void CreateInputNodes(UMaterialFunction* MF,
        TArray<UMaterialExpressionFunctionInput*>& OutInputs);
    static UMaterialExpressionCustom* CreateCustomNode(UMaterialFunction* MF,
        const TArray<UMaterialExpressionFunctionInput*>& Inputs);
    static void CreateOutputNodes(UMaterialFunction* MF,
        UMaterialExpressionCustom* CustomNode, const TArray<UMaterialExpressionFunctionInput*>& Inputs);
    static bool CreateAttributesNodes(UMaterialFunction* MF);
};

#endif // WITH_EDITOR
