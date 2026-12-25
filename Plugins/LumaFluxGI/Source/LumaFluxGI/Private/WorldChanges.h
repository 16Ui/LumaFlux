#pragma once
#include "CoreMinimal.h"
#include "SceneViewExtension.h"

// 仅由 -LFWorldGI 注册。场景对象由世界拥有，跟踪器不持有强引用。
class FLFWorldChanges final : public FSceneViewExtensionBase
{
public:
    explicit FLFWorldChanges(const FAutoRegister& Register);
    ~FLFWorldChanges() override;
    void SetupViewFamily(FSceneViewFamily&) override {}
    void SetupView(FSceneViewFamily& Family, FSceneView& View) override;
    void BeginRenderViewFamily(FSceneViewFamily&) override {}
private:
    struct FTracker;
    FDelegateHandle Cleanup;
    TMap<TWeakObjectPtr<UWorld>, TUniquePtr<FTracker>> Worlds;
};
