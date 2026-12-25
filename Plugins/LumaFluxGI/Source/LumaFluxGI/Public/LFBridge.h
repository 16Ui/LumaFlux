#pragma once
#include "SceneView.h"

// 由视图族持有这一帧的不可变副本。跨 Renderer / 插件 DLL 按字符串比较，不能比较静态地址。
struct FLFViewData final : public ISceneViewFamilyExtentionData
{
    inline static const FString GSubclassIdentifier=TEXT("LumaFlux.Spatial.1");
    const TCHAR* GetSubclassIdentifier() const override { return TEXT("LumaFlux.Spatial.1"); }
    struct FEntry
    {
        FVector Eye;
        TArray<FVector4f> Spheres;
    };
    TArray<FEntry> Views;
};

inline const TArray<FVector4f>* LFDirtySpheres(const FSceneView& View)
{
    if (View.Family)
        if (const auto* Data=View.Family->GetExtentionData<FLFViewData>())
            for (const auto& Entry:Data->Views)
                if (Entry.Eye.Equals(View.ViewMatrices.GetViewOrigin(),0.01))
                    return &Entry.Spheres;
    return nullptr;
}
