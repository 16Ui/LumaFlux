#include "CoreMinimal.h"
#include "Editor.h"
#include "Engine/World.h"
#include "Engine/PointLight.h"
#include "Components/PointLightComponent.h"
#include "LevelEditorViewport.h"
#include "Misc/CoreDelegates.h"
#include "Brushes/SlateRoundedBoxBrush.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Docking/TabManager.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/IMainFrameModule.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Modules/ModuleManager.h"
#include "Styling/AppStyle.h"
#include "Styling/CoreStyle.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/Text/STextBlock.h"
#include "WorkspaceMenuStructure.h"
#include "WorkspaceMenuStructureModule.h"

DEFINE_LOG_CATEGORY_STATIC(LogLumaFluxEditor, Log, All);

namespace LumaFluxEditor
{
const FName PanelId(TEXT("LumaFluxGI.Panel"));
const FLinearColor Accent(0.16f, 0.83f, 0.70f);
const FLinearColor Muted(0.56f, 0.64f, 0.71f);
const FLinearColor Amber(1.f, 0.65f, 0.25f);
const FSlateRoundedBoxBrush Card(FLinearColor(0.044f, 0.057f, 0.076f), 7.f);
const FSlateRoundedBoxBrush Background(FLinearColor(0.018f, 0.024f, 0.034f), 0.f);

enum class EControl : uint8 { Profile, ShowDirty, Protection, Diagnostics, Queue, Enabled, Reuse };
constexpr const TCHAR* Controls[] = {
    TEXT("r.LumaFluxGI.Profile"), TEXT("r.LumaFluxGI.ShowDirty"),
    TEXT("r.LumaFluxGI.WorldProtection"), TEXT("r.LumaFluxGI.Diagnostics"), TEXT("r.LumaFlux.ScreenQueue"),
    TEXT("r.LumaFluxGI.Enabled"), TEXT("r.LumaFluxGI.ProbeReuse")
};

IConsoleVariable* FindControl(EControl Key)
{
    return IConsoleManager::Get().FindConsoleVariable(Controls[static_cast<uint8>(Key)]);
}

int32 ReadInt(const TCHAR* Name)
{
    const IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name);
    return Var ? Var->GetInt() : -1;
}

float ReadTime(const TCHAR* Name)
{
    const IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name);
    const float Value = Var ? Var->GetFloat() : -1.f;
    return FMath::IsFinite(Value) && Value >= 0.f ? Value : -1.f;
}

FText Count(int32 Value)
{
    return Value >= 0 ? FText::AsNumber(Value) : FText::FromString(TEXT("暂无数据"));
}

FText Duration(float Value, const TCHAR* Unit)
{
    return Value >= 0.f ? FText::FromString(FString::Printf(TEXT("%.2f %s"), Value, Unit))
                        : FText::FromString(TEXT("暂无数据"));
}

TSharedRef<STextBlock> Label(const TCHAR* Text, int32 Size = 10, FLinearColor Color = Muted)
{
    return SNew(STextBlock).Text(FText::FromString(Text)).ColorAndOpacity(Color)
        .Font(FCoreStyle::GetDefaultFontStyle(TEXT("Regular"), Size));
}

class SLumaFluxPanel final : public SCompoundWidget
{
public:
    SLATE_BEGIN_ARGS(SLumaFluxPanel) {}
    SLATE_END_ARGS()

    void Construct(const FArguments&)
    {
        ButtonStyle = FAppStyle::GetWidgetStyle<FButtonStyle>("Button");
        ButtonStyle.SetNormal(FSlateRoundedBoxBrush(FLinearColor::White, 5.f))
            .SetHovered(FSlateRoundedBoxBrush(FLinearColor::White, 5.f, Accent, 1.f))
            .SetPressed(FSlateRoundedBoxBrush(Accent, 5.f));
        ChildSlot
        [
            SNew(SBorder).BorderImage(&Background).Padding(14)
            [
                SNew(SScrollBox)
                + SScrollBox::Slot().Padding(2, 0, 2, 12)
                [
                    SNew(SVerticalBox)
                    + SVerticalBox::Slot().AutoHeight()[ Label(TEXT("LumaFlux  /  全局光照"), 16, Accent) ]
                    + SVerticalBox::Slot().AutoHeight().Padding(0, 5, 0, 0)
                    [ SAssignNew(Status, STextBlock).AutoWrapText(true) ]
                ]
                + SScrollBox::Slot().Padding(0, 0, 0, 10)
                [
                    SNew(SBorder).BorderImage(&Card).Padding(12)
                    [
                        SNew(SVerticalBox)
                        + SVerticalBox::Slot().AutoHeight()
                    [
                        SNew(SVerticalBox).Visibility(bMatched ? EVisibility::Visible : EVisibility::Collapsed)
                        + SVerticalBox::Slot().AutoHeight()[ Label(TEXT("原生预算  ·  继承视口质量设置"), 10, Accent) ]
                        + SVerticalBox::Slot().AutoHeight().Padding(0, 8)
                        [ Toggle(EControl::Enabled, TEXT("启用 LumaFlux 探针调度与历史复用")) ]
                        + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 8)
                        [ Toggle(EControl::Reuse, TEXT("P7 接收面短历史（关闭后使用 P6 严格失效）")) ]
                        + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 8)
                        [ SAssignNew(HistoryStatus, STextBlock).AutoWrapText(true).ColorAndOpacity(Muted) ]
                    ]
                    + SVerticalBox::Slot().AutoHeight()
                    [
                        SNew(SVerticalBox).Visibility(bMatched ? EVisibility::Collapsed : EVisibility::Visible)
                        + SVerticalBox::Slot().AutoHeight()[ Label(TEXT("渲染预算")) ]
                        + SVerticalBox::Slot().AutoHeight().Padding(0, 6, 0, 0)
                        [
                            Pair(Option(EControl::Profile, 0, TEXT("原生预算")), Option(EControl::Profile, 1, TEXT("优化快速")))
                        ]
                        + SVerticalBox::Slot().AutoHeight().Padding(0, 5, 0, 12)
                        [
                            Pair(Option(EControl::Profile, 2, TEXT("均衡")), Option(EControl::Profile, 3, TEXT("省电")))
                        ]
                    ]
                        + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 12)
                        [ Toggle(EControl::Queue, TEXT("GPU 活跃探针间接派发")) ]
                        + SVerticalBox::Slot().AutoHeight()[ Label(TEXT("场景变化保护")) ]
                        + SVerticalBox::Slot().AutoHeight().Padding(0, 6, 0, 12)
                        [
                            SNew(SHorizontalBox)
                            + SHorizontalBox::Slot().FillWidth(1)[ Option(EControl::Protection, 1, TEXT("局部"), TEXT("保护发生变化的区域")) ]
                            + SHorizontalBox::Slot().FillWidth(1).Padding(6, 0)[ Option(EControl::Protection, 2, TEXT("全局"), TEXT("发生变化时保护全屏")) ]
                            + SHorizontalBox::Slot().FillWidth(1)[ Option(EControl::Protection, 0, TEXT("关闭"), TEXT("关闭额外保护，动态物体可能产生拖影")) ]
                        ]
                        + SVerticalBox::Slot().AutoHeight()
                        [
                            Pair(Toggle(EControl::ShowDirty, TEXT("区域可视化")), Toggle(EControl::Diagnostics, TEXT("实时统计")))
                        ]
                    ]
                ]
                + SScrollBox::Slot().Padding(0, 0, 0, 6)[ Pair(Metric(TEXT("整帧 GPU"), GPU), Metric(TEXT("GI 可测项累计"), GI)) ]
                + SScrollBox::Slot().Padding(0, 0, 0, 6)[ Pair(Metric(TEXT("CPU 跟踪更新"), CPU), Metric(TEXT("活跃射线方向"), Rays)) ]
                + SScrollBox::Slot().Padding(0, 0, 0, 6)[ Pair(Metric(TEXT("探针复用率"), Ratio), Metric(TEXT("复用 / 总探针"), Probes)) ]
                + SScrollBox::Slot().Padding(0, 0, 0, 10)[ Pair(Metric(TEXT("脏区数量"), Regions), Metric(TEXT("变化 / 跟踪对象"), Objects)) ]
                + SScrollBox::Slot()
                [
                    SNew(STextBlock).Text(FText::FromString(TEXT("GI 分项可能并行执行。探针与射线来自延迟回读。复用率包含全部历史命中。保护半径只反映本帧提交给着色器的范围。")))
                        .AutoWrapText(true).ColorAndOpacity(Muted)
                ]
            ]
        ];
        Refresh();
        if (!bAudit) RegisterActiveTimer(0.25f, FWidgetActiveTimerDelegate::CreateSP(this, &SLumaFluxPanel::Poll));
    }

    void AuditStep() { Poll(0,0); }
    bool AuditComplete() const { return bMatched && AuditTicks >= 112; }

private:
    const bool bMatched = FParse::Param(FCommandLine::Get(), TEXT("LFEditorMatched"));
    const bool bWorld = FParse::Param(FCommandLine::Get(), TEXT("LFWorldGI")) &&
                        FParse::Param(FCommandLine::Get(), TEXT("LFAdaptiveGI"));
    const bool bAudit = FParse::Param(FCommandLine::Get(), TEXT("LFPanelAudit"));
    int32 LastAuditCount = -1;
    int32 AuditTicks = 0;
    int32 Values[UE_ARRAY_COUNT(Controls)] = {};
    bool Writable[UE_ARRAY_COUNT(Controls)] = {};
    FButtonStyle ButtonStyle;
    TSharedPtr<STextBlock> HistoryStatus, Status, GPU, GI, CPU, Rays, Ratio, Probes, Regions, Objects;

    static TSharedRef<SWidget> Pair(TSharedRef<SWidget> Left, TSharedRef<SWidget> Right)
    {
        return SNew(SHorizontalBox)
            + SHorizontalBox::Slot().FillWidth(1).Padding(0, 0, 3, 0)[ Left ]
            + SHorizontalBox::Slot().FillWidth(1).Padding(3, 0, 0, 0)[ Right ];
    }

    static TSharedRef<SWidget> Metric(const TCHAR* Title, TSharedPtr<STextBlock>& Value)
    {
        return SNew(SBorder).BorderImage(&Card).Padding(10, 7)
        [
            SNew(SVerticalBox)
            + SVerticalBox::Slot().AutoHeight()[ Label(Title, 9) ]
            + SVerticalBox::Slot().AutoHeight().Padding(0, 3, 0, 0)
            [
                SAssignNew(Value, STextBlock).Font(FCoreStyle::GetDefaultFontStyle(TEXT("Bold"), 12))
                    .ColorAndOpacity(FLinearColor::White).AutoWrapText(true)
            ]
        ];
    }

    bool CanEdit(EControl Key) const
    {
        if (bMatched)
        {
            if (!bWorld || !Writable[static_cast<uint8>(Key)] || Key == EControl::Profile) return false;
            if (Key == EControl::Enabled || Key == EControl::Diagnostics) return true;
            if (Values[static_cast<uint8>(EControl::Enabled)] != 1) return false;
            return Key != EControl::Reuse || (Values[static_cast<uint8>(EControl::Queue)] == 1 &&
                Values[static_cast<uint8>(EControl::Protection)] == 1);
        }
        return bWorld && Writable[static_cast<uint8>(Key)] &&
            (Key != EControl::Queue || (Values[0] > 0 && FParse::Param(FCommandLine::Get(),TEXT("LFRDGQueue"))));
    }

    // 统计字段始终只读。每次查找，避免热重载后保留旧指针。
    void Apply(EControl Key, int32 Value)
    {
        IConsoleVariable* Var = FindControl(Key);
        if (CanEdit(Key) && Var && !Var->TestFlags(ECVF_ReadOnly))
        {
            Var->Set(Value, ECVF_SetByConsole);
            Refresh();
        }
    }

    FSlateColor OptionColor(EControl Key, int32 Value, bool bText) const
    {
        const bool bSelected = Values[static_cast<uint8>(Key)] == Value;
        if (bText) return bSelected ? FSlateColor(FLinearColor::Black) : FSlateColor(FLinearColor::White);
        return FSlateColor(bSelected ? Accent : FLinearColor(0.085f, 0.108f, 0.143f));
    }

    FReply Choose(EControl Key, int32 Value)
    {
        Apply(Key, Value);
        return FReply::Handled();
    }

    TSharedRef<SWidget> Option(EControl Key, int32 Value, const TCHAR* Title, const TCHAR* Hint = nullptr)
    {
        return SNew(SButton).ButtonStyle(&ButtonStyle).HAlign(HAlign_Center).ContentPadding(FMargin(2, 6))
            .ToolTipText(FText::FromString(Hint ? Hint : Title)).IsEnabled(this, &SLumaFluxPanel::CanEdit, Key)
            .ButtonColorAndOpacity(this, &SLumaFluxPanel::OptionColor, Key, Value, false)
            .OnClicked(this, &SLumaFluxPanel::Choose, Key, Value)
            [
                SNew(STextBlock).Text(FText::FromString(Title))
                .ColorAndOpacity(this, &SLumaFluxPanel::OptionColor, Key, Value, true)
            ];
    }

    ECheckBoxState Checked(EControl Key) const
    {
        if (Key==EControl::Queue && !CanEdit(Key)) return ECheckBoxState::Unchecked;
        const int32 Value = Values[static_cast<uint8>(Key)];
        return Value == 1 ? ECheckBoxState::Checked : Value == 0 ? ECheckBoxState::Unchecked : ECheckBoxState::Undetermined;
    }

    void OnToggle(ECheckBoxState State, EControl Key)
    {
        Apply(Key, State == ECheckBoxState::Checked ? 1 : 0);
    }

    TSharedRef<SWidget> Toggle(EControl Key, const TCHAR* Title)
    {
        return SNew(SCheckBox).IsEnabled(this, &SLumaFluxPanel::CanEdit, Key)
            .IsChecked(this, &SLumaFluxPanel::Checked, Key)
            .OnCheckStateChanged(this, &SLumaFluxPanel::OnToggle, Key)
            [ Label(Title, 10, FLinearColor::White) ];
    }

    EActiveTimerReturnType Poll(double, float)
    {
        // 仅独立的隐藏审计进程自动切换，走与用户点击相同的回调。
        if (bAudit && bWorld && bMatched)
        {
            ++AuditTicks;
            switch (AuditTicks)
            {
            case 16: Apply(EControl::Reuse,0); break;
            case 24: Apply(EControl::Reuse,1); Apply(EControl::ShowDirty,1); break;
            case 32: Choose(EControl::Protection,2); break;
            case 40: Choose(EControl::Protection,0); break;
            case 48: Choose(EControl::Protection,1); Apply(EControl::ShowDirty,0); break;
            case 56: Apply(EControl::Queue,0); break;
            case 64: Apply(EControl::Queue,1); break;
            case 72: Apply(EControl::Enabled,0); break;
            case 80: Apply(EControl::Enabled,1); break;
            case 88: Apply(EControl::Diagnostics,0); break;
            case 96: Apply(EControl::Diagnostics,1); break;
            default: break;
            }
        }
        else if (bAudit && bWorld)
        {
            ++AuditTicks;
            if (AuditTicks==24) { Choose(EControl::Profile,0); Apply(EControl::ShowDirty,1); }
            if (AuditTicks==32) { Choose(EControl::Profile,2); Choose(EControl::Protection,2); }
            if (AuditTicks==40) { Choose(EControl::Profile,3); Choose(EControl::Protection,0); }
            if (AuditTicks==48) { Choose(EControl::Profile,1); Choose(EControl::Protection,1); Apply(EControl::ShowDirty,0); }
            if (AuditTicks==60 && CanEdit(EControl::Queue)) Apply(EControl::Queue,0);
            if (AuditTicks==68 && CanEdit(EControl::Queue)) Apply(EControl::Queue,1);
            if (AuditTicks==76) Apply(EControl::Diagnostics,0);
            if (AuditTicks==84) Apply(EControl::Diagnostics,1);
        }
        Refresh();
        return EActiveTimerReturnType::Continue;
    }

    void Refresh()
    {
        // 同一轮刷新共用采样值，绘制按钮时不重复访问控制台管理器。
        for (SIZE_T Index = 0; Index < UE_ARRAY_COUNT(Controls); ++Index)
        {
            const IConsoleVariable* Var = FindControl(static_cast<EControl>(Index));
            Values[Index] = Var ? Var->GetInt() : -1;
            Writable[Index] = Var && !Var->TestFlags(ECVF_ReadOnly);
        }
        const int32 Profile = Values[static_cast<uint8>(EControl::Profile)];
        const int32 ShowDirty = Values[static_cast<uint8>(EControl::ShowDirty)];
        const int32 Protection = Values[static_cast<uint8>(EControl::Protection)];
        const int32 Diagnostics = Values[static_cast<uint8>(EControl::Diagnostics)];
        const int32 Route = ReadInt(TEXT("r.LumaFlux.PairedPath"));
        const int32 Enable = Values[static_cast<uint8>(EControl::Enabled)];
        const int32 Reuse = Values[static_cast<uint8>(EControl::Reuse)];
        const int32 ViewFlags = ReadInt(TEXT("r.LumaFluxGI.Stats.EditorFlags"));
        const int32 Guard = ReadInt(TEXT("r.LumaFluxGI.Stats.GuardCm"));
        const bool bReady = (!bMatched || (Route==9 && Enable>=0 && Enable<=1 && Reuse>=0 && Reuse<=1 &&
                            Writable[static_cast<uint8>(EControl::Queue)])) && Profile >= 0 && Profile <= 3 && ShowDirty >= 0 && ShowDirty <= 1 &&
                            Protection >= 0 && Protection <= 2 && Diagnostics >= 0 && Diagnostics <= 1;
        // 暂停时不展示上一次的读数，负数与有效的零值分别处理。
        const int32 LastView = ReadInt(TEXT("r.LumaFluxGI.Stats.ViewFrame"));
        const int32 Frame = int32(GFrameCounter & 0x7fffffff);
        const bool bLive = bWorld && Diagnostics == 1 && LastView >= 0 && Frame-LastView <= 60;
        const int32 LastSample = ReadInt(TEXT("r.LumaFluxGI.Stats.SampleFrame"));
        const bool bQueue = CanEdit(EControl::Queue) && Checked(EControl::Queue)==ECheckBoxState::Checked;
        const bool bProbeData = bLive && bQueue && LastSample >= 0 && Frame-LastSample <= 60;
        const float GPUms = bLive ? ReadTime(TEXT("r.LumaFluxGI.Stats.GPUms")) : -1.f;
        const float FullGI = bLive ? ReadTime(TEXT("r.LumaFluxGI.Stats.GIms")) : -1.f;
        const float PartialGI = bLive ? ReadTime(TEXT("r.LumaFluxGI.Stats.GIPartialMs")) : -1.f;
        const bool Partial = FullGI < 0.f && PartialGI >= 0.f;
        const float GIms = Partial ? PartialGI : FullGI;
        const float CPUus = bLive ? ReadTime(TEXT("r.LumaFluxGI.Stats.CPUus")) : -1.f;
        const int32 Tracked = bLive ? ReadInt(TEXT("r.LumaFluxGI.Stats.Tracked")) : -1;
        const int32 Changed = bLive ? ReadInt(TEXT("r.LumaFluxGI.Stats.Changed")) : -1;
        const int32 Total = bProbeData ? ReadInt(TEXT("r.LumaFluxGI.Stats.Probes")) : -1;
        const int32 Reused = bProbeData ? ReadInt(TEXT("r.LumaFluxGI.Stats.Reused")) : -1;
        const int32 RayCount = bProbeData ? ReadInt(TEXT("r.LumaFluxGI.Stats.Rays")) : -1;
        const int32 RegionCount = bLive ? ReadInt(TEXT("r.LumaFluxGI.Stats.Regions")) : -1;
        const int32 Valid = (GPUms >= 0) + (GIms >= 0) + (CPUus >= 0) + (Tracked >= 0) +
            (Changed >= 0) + (Total >= 0) + (Reused >= 0) + (RayCount >= 0) + (RegionCount >= 0);
        const bool bConsistent = Total < 0 || Reused <= Total;

        GPU->SetText(Duration(GPUms, TEXT("ms")));
        GI->SetText(Duration(GIms, Partial ? TEXT("ms (3/4)") : TEXT("ms (4/4)")));
        GI->SetToolTipText(FText::FromString(Partial ? TEXT("本帧未收到 LumenSceneUpdate 计时，仅显示同一数据包内的缓冲更新、光照与探针采集耗时之和。") : TEXT("同一数据包内四项 GI 耗时累计，含可能重叠的异步工作。")));
        CPU->SetText(Duration(CPUus, TEXT("μs")));
        Rays->SetText(Count(RayCount));
        Regions->SetText(Count(RegionCount));
        Objects->SetText(FText::Format(INVTEXT("{0} / {1}"), Count(Changed), Count(Tracked)));
        Probes->SetText(FText::Format(INVTEXT("{0} / {1}"), Count(Reused), Count(Total)));
        Ratio->SetText(Total > 0 && Reused >= 0 && bConsistent
            ? FText::FromString(FString::Printf(TEXT("%.1f%%"), 100.0 * Reused / Total))
            : FText::FromString(TEXT("暂无数据")));

        if (bMatched)
        {
            FString Info;
            if (Route!=9) Info=TEXT("需要配套 Renderer 扩展，调度路径应为 9。");
            else if (Enable!=1) Info=TEXT("探针调度已关闭，保持原生预算。");
            else if (!bQueue || Protection!=1) Info=TEXT("短历史暂停，需启用间接派发和局部保护。");
            else if (Reuse!=1) Info=TEXT("路径 9 · P6 严格失效");
            else if (Guard>0) Info=FString::Printf(TEXT("路径 9 · P7 近灯保护半径 %d 厘米"),Guard);
            else Info=TEXT("路径 9 · P7 待命，等待符合条件的连续点光变化。");
            HistoryStatus->SetText(FText::FromString(Info));
            if (bAudit && AuditTicks>=15 && AuditTicks%8==7 && AuditTicks<=111)
            {
                UE_LOG(LogLumaFluxEditor, Display, TEXT("LF tick=%d route=%d enabled=%d reuse=%d protection=%d dirty=%d queue=%d stats=%d flags=%08x guard=%d valid=%d probes=%d reused=%d rays=%d"),
                    AuditTicks,Route,Enable,Reuse,Protection,ShowDirty,int32(bQueue),Diagnostics,uint32(ViewFlags),Guard,Valid,Total,Reused,RayCount);
                UE_LOG(LogLumaFluxEditor, Display, TEXT("LF budget tick=%d spacing=%d integrate=%d oct=%d cache=%d filter=%d history=%d"),
                    AuditTicks,ReadInt(TEXT("r.Lumen.ScreenProbeGather.DownsampleFactor")),
                    ReadInt(TEXT("r.Lumen.ScreenProbeGather.IntegrateDownsampleFactor")),
                    ReadInt(TEXT("r.Lumen.ScreenProbeGather.TracingOctahedronResolution")),
                    ReadInt(TEXT("r.Lumen.ScreenProbeGather.RadianceCache.NumProbesToTraceBudget")),
                    ReadInt(TEXT("r.Lumen.ScreenProbeGather.SpatialFilterNumPasses")),
                    ReadInt(TEXT("r.Lumen.ScreenProbeGather.Temporal.MaxFramesAccumulated")));
            }
        }
        FString State;
        if (!bWorld) State = TEXT("未启用自适应 GI，请通过 LumenEditor.cmd 启动。");
        else if (!bReady) State = TEXT("部分控制项缺失或取值无效，请检查运行时模块。");
        else if (Diagnostics != 1) State = TEXT("实时统计已关闭");
        else if (!bLive) State = TEXT("等待透视视口刷新，请开启实时渲染。");
        else if (!bQueue) State = TEXT("间接派发未启用，探针和射线统计暂停。");
        else if (!bConsistent) State = TEXT("探针计数不一致，复用率暂不可用。");
        else if (Valid == 0) State = TEXT("等待数据，请确认视口已开启实时渲染。");
        else if (Valid < 9) State = FString::Printf(TEXT("部分数据有效  ·  %d / 9 项"), Valid);
        else State = TEXT("实时统计  ·  9 / 9 项有效");
        Status->SetText(FText::FromString(State));
        Status->SetColorAndOpacity(bReady && bWorld && bConsistent && Valid == 9 ? Accent : Amber);

        if (bAudit && (LastAuditCount != Valid || (AuditTicks <= 48 && AuditTicks % 8 == 0)))
        {
            LastAuditCount = Valid;
            UE_LOG(LogLumaFluxEditor, Display, TEXT("LF PANEL audit world=%d ready=%d Profile=%d ShowDirty=%d WorldProtection=%d Diagnostics=%d valid=%d/9 GPUms=%.3f GIms=%.3f GIpartialMs=%.3f CPUus=%.2f Tracked=%d Changed=%d Probes=%d Reused=%d Rays=%d Regions=%d Queue=%d"),
                int32(bWorld), int32(bReady), Profile, ShowDirty, Protection, Diagnostics, Valid,
                GPUms, FullGI, PartialGI, CPUus, Tracked, Changed, Total, Reused, RayCount, RegionCount, int32(bQueue));
        }
    }
};

static TWeakPtr<SLumaFluxPanel> AuditPanel;
class FEditorModule final : public IModuleInterface
{
public:
    virtual void StartupModule() override
    {
        if (!GIsEditor || IsRunningCommandlet() || !FSlateApplication::IsInitialized()) return;

        FGlobalTabmanager::Get()->RegisterNomadTabSpawner(PanelId, FOnSpawnTab::CreateStatic(&SpawnPanel))
            .SetDisplayName(INVTEXT("LumaFlux 全局光照"))
            .SetTooltipText(INVTEXT("调整光照预算与场景变化保护，查看实时统计"))
            .SetGroup(WorkspaceMenu::GetMenuStructure().GetToolsCategory());
        FTabManager::RegisterDefaultTabWindowSize(PanelId, FVector2D(416, 636));
        bRegistered = true;
        if (FParse::Param(FCommandLine::Get(), TEXT("LFPanelAudit")))
            FCoreDelegates::OnEndFrame.AddRaw(this, &FEditorModule::AuditFrame);

        if (FParse::Param(FCommandLine::Get(), TEXT("LFPanelAudit")) || FParse::Param(FCommandLine::Get(), TEXT("LFPanel")))
        {
            IMainFrameModule& Frame = IMainFrameModule::Get();
            if (Frame.IsWindowInitialized()) OpenPanel();
            else Frame.OnMainFrameCreationFinished().AddRaw(this, &FEditorModule::OnFrameReady);
        }
    }

    virtual void ShutdownModule() override
    {
        if (!bRegistered) return;
        FCoreDelegates::OnEndFrame.RemoveAll(this);
        if (IMainFrameModule* Frame = FModuleManager::GetModulePtr<IMainFrameModule>("MainFrame"))
        {
            Frame->OnMainFrameCreationFinished().RemoveAll(this);
        }
        if (FSlateApplication::IsInitialized())
        {
            if (TSharedPtr<SDockTab> Tab = FGlobalTabmanager::Get()->FindExistingLiveTab(PanelId))
            {
                Tab->RequestCloseTab();
            }
            FGlobalTabmanager::Get()->UnregisterNomadTabSpawner(PanelId);
            FTabManager::UnregisterDefaultTabWindowSize(PanelId);
        }
    }

private:
    bool bRegistered = false;
    TWeakObjectPtr<APointLight> AuditLight;

    static TSharedRef<SDockTab> SpawnPanel(const FSpawnTabArgs&)
    {
        auto Widget = SNew(SLumaFluxPanel);
        AuditPanel = Widget;
        return SNew(SDockTab).TabRole(ETabRole::NomadTab)[ Widget ];
    }

    void AuditFrame()
    {
        // 隐藏窗口会暂停重绘。仅在审计进程中强制产生视口帧，不修改用户的实时预览偏好。
        auto Widget = AuditPanel.Pin();
        if (!GEditor || !Widget || GFrameCounter < 5 || IsEngineExitRequested()) return;
        for (FLevelEditorViewportClient* Client : GEditor->GetLevelViewportClients())
        {
            if (!Client || !Client->Viewport || !Client->IsPerspective()) continue;
            const FIntPoint Size = Client->Viewport->GetSizeXY();
            if (Size.X < 16 || Size.Y < 16) continue;
            // 仅隐藏审计创建瞬态点灯，默认模板也能验证实际编码和严格回退。
            if (FParse::Param(FCommandLine::Get(),TEXT("LFEditorMatched")))
            {
                UWorld* World=Client->GetWorld();
                if (!World || World->WorldType!=EWorldType::Editor) continue;
                if (!AuditLight.IsValid())
                {
                    FActorSpawnParameters Params;
                    Params.ObjectFlags=RF_Transient;
                    Params.bTemporaryEditorActor=true;
                    Params.SpawnCollisionHandlingOverride=ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
                    AuditLight=World->SpawnActor<APointLight>(Client->GetViewLocation(),FRotator::ZeroRotator,Params);
                    if (AuditLight.IsValid())
                    {
                        auto* Light=AuditLight->FindComponentByClass<UPointLightComponent>();
                        Light->SetMobility(EComponentMobility::Movable);
                        Light->SetUseInverseSquaredFalloff(true);
                        Light->SetIntensityUnits(ELightUnits::Candelas);
                        Light->SetAttenuationRadius(800.f);
                    }
                }
                if (AuditLight.IsValid())
                    AuditLight->FindComponentByClass<UPointLightComponent>()->SetIntensity(100.f+float(GFrameCounter%2));
            }
            Client->Viewport->Draw(false);
            if (GFrameCounter % 4 == 0) Widget->AuditStep();
            if (Widget->AuditComplete())
            {
                if (AuditLight.IsValid()) AuditLight->Destroy();
                RequestEngineExit(TEXT("LumaFlux editor audit complete"));
            }
            break;
        }
    }

    void OnFrameReady(TSharedPtr<SWindow>, bool bStartupDialog)
    {
        if (!bStartupDialog)
        {
            IMainFrameModule::Get().OnMainFrameCreationFinished().RemoveAll(this);
            OpenPanel();
        }
    }

    static void OpenPanel()
    {
        const TSharedPtr<SDockTab> Tab = FGlobalTabmanager::Get()->TryInvokeTab(PanelId);
        UE_LOG(LogLumaFluxEditor, Display, TEXT("LF PANEL opened=%d audit=%d"),
            int32(Tab.IsValid()), int32(FParse::Param(FCommandLine::Get(), TEXT("LFPanelAudit"))));
    }
};
}

IMPLEMENT_MODULE(LumaFluxEditor::FEditorModule, LumaFluxEditor)
