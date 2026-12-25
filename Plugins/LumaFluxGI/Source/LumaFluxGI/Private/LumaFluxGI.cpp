#include "Modules/ModuleManager.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"
#include "SceneViewExtension.h"
#include "WorldChanges.h"
#include "SceneView.h"
#include "SceneTexturesConfig.h"
#include "SceneRenderTargetParameters.h"
#include "GlobalShader.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphResources.h"
#include "RenderGraphUtils.h"
#include "ShaderParameterStruct.h"
#include "HAL/IConsoleManager.h"
#include "Misc/CoreDelegates.h"
#include "Engine/Engine.h"
#include "RHIGPUReadback.h"
#include "Math/Float16Color.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "PostProcess/PostProcessMaterialInputs.h"
#include "ScreenPass.h"
#include "Misc/FileHelper.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"

static TAutoConsoleVariable<int32> CVarMode(TEXT("r.LumaFluxGI.Mode"), 6,
 TEXT("U0 synthetic input POC: 0 off, 1 depth, 2 normal, 3 base color, 4 velocity, 5 physical HDR, 6 calibration composite, 7 U1 basic GI composite, 8 U1 GI-only"), ECVF_RenderThreadSafe);
class FLumaFluxInputCS : public FGlobalShader {
 DECLARE_GLOBAL_SHADER(FLumaFluxInputCS);
 SHADER_USE_PARAMETER_STRUCT(FLumaFluxInputCS, FGlobalShader);
 BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
  SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputColor)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputDepth)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputNormal)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputMaterial)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputBaseColor)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputVelocity)
  SHADER_PARAMETER(FIntPoint, Extent)
  SHADER_PARAMETER(int32, Mode)
  SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, Output)
 END_SHADER_PARAMETER_STRUCT()
 static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& P) { return IsFeatureLevelSupported(P.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FLumaFluxInputCS, "/LumaFluxGI/InputComposite.usf", "MainCS", SF_Compute);

class FLumaFluxProbeCS : public FGlobalShader {
 DECLARE_GLOBAL_SHADER(FLumaFluxProbeCS);
 SHADER_USE_PARAMETER_STRUCT(FLumaFluxProbeCS, FGlobalShader);
 BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
  SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SourceColor)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D, CompositeColor)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D, ProbeDepth)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D, ProbeNormal)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D, ProbeBase)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D, ProbeMaterial)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D, ProbeVelocity)
  SHADER_PARAMETER(FIntVector4, ProbeRect)
  SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, Samples)
 END_SHADER_PARAMETER_STRUCT()
 static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& P) { return IsFeatureLevelSupported(P.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FLumaFluxProbeCS, "/LumaFluxGI/InputProbe.usf", "ProbeCS", SF_Compute);

struct FU0Range {
 FVector4f Min=FVector4f(FLT_MAX,FLT_MAX,FLT_MAX,FLT_MAX), Max=FVector4f(-FLT_MAX,-FLT_MAX,-FLT_MAX,-FLT_MAX);
 int32 Count=0, Invalid=0, Nonzero=0;
 double Sum=0;
 void Add(const FVector4f& C) {
  if (!FMath::IsFinite(C.X)||!FMath::IsFinite(C.Y)||!FMath::IsFinite(C.Z)||!FMath::IsFinite(C.W)) { ++Invalid; return; }
  for(int32 I=0;I<4;++I) { Min[I]=FMath::Min(Min[I],C[I]); Max[I]=FMath::Max(Max[I],C[I]); }
  Sum+=C.X+C.Y+C.Z; ++Count; Nonzero+=(C.X!=0||C.Y!=0||C.Z!=0);
 }
 void Log(const TCHAR* Stage,int32 Mode,uint32 Frame,int32 Record=-1) const {
  UE_LOG(LogTemp,Display,TEXT("U0 CHAIN stage=%s mode=%d frame=%u record=%d samples=%d invalid=%d nonzeroRGB=%d min=(%g,%g,%g,%g) max=(%g,%g,%g,%g) meanRGB=%g"),Stage,Mode,Frame,Record,Count,Invalid,Nonzero,Min.X,Min.Y,Min.Z,Min.W,Max.X,Max.Y,Max.Z,Max.W,Count?Sum/(3*Count):0);
 }
};
static_assert(sizeof(FVector4f)==16,"Probe binary/shader float4 stride must be 16 bytes");
struct FU0PendingProbe {
 int32 Mode; uint32 Frame;
 TUniquePtr<FRHIGPUBufferReadback> Readback;
};
struct FU0PendingTexture {
 FString Stage; int32 Mode; uint32 Frame; FIntPoint Size; EPixelFormat Format;
 TUniquePtr<FRHIGPUTextureReadback> Readback;
};

#include "U1Pipeline.h"

class FLumaFluxViewExtension final : public FSceneViewExtensionBase {
public:
 FLumaFluxViewExtension(const FAutoRegister& R) : FSceneViewExtensionBase(R) {}
 void SetupViewFamily(FSceneViewFamily&) override {}
 void SetupView(FSceneViewFamily&, FSceneView&) override {}
 void BeginRenderViewFamily(FSceneViewFamily&) override {}
 void PrePostProcessPass_RenderThread(FRDGBuilder& Graph, const FSceneView& V, const FPostProcessingInputs&) override {
  DrainReadbacks();
  const int32 Mode = CVarMode.GetValueOnRenderThread();
  if (V.GetFeatureLevel() < ERHIFeatureLevel::SM5 || !V.bIsViewInfo) return;
  const bool bU1 = Mode>=7 && Mode<=11;
  const bool bValidateTwoViews = bU1 && FLumaFluxU1Validation::Enabled() && V.Family->Views.Num()==2;
  if (V.Family->Views.Num() != 1 && !bValidateTwoViews) return;
  if (Mode != StableMode) { StableMode=Mode; StableFrames=0; }
  ++StableFrames;
  const bool Capture = IsValidation() && StableFrames>=8 && Mode!=LastProbeMode;
  // Public Renderer API: no FViewInfo cast or Internal/PostProcessInputs include.
  auto SceneTextures = CreateSceneTextureShaderParameters(Graph, V, ESceneTextureSetupMode::All);
  if (!SceneTextures.SceneTextures) return;
  const auto* T = SceneTextures.SceneTextures->GetParameters().GetContents();
  if (!T->SceneColorTexture || !T->SceneDepthTexture || !T->GBufferATexture || !T->GBufferBTexture || !T->GBufferCTexture || !T->GBufferVelocityTexture) return;
  if (bU1) { U1.Add(Graph,V,T,Mode); return; }
  U1.Reset();
  FRDGTextureRef Color = T->SceneColorTexture;
  if (Capture) {
   const auto& PP=V.FinalPostProcessSettings;
   UE_LOG(LogTemp,Display,TEXT("U0 EFFECTIVE PP mode=%d frame=%u method=%d physical=%d bias=%g ISO=%g shutter=%g fstop=%g sceneTint=(%g,%g,%g)"),Mode,V.Family->FrameNumber,int32(PP.AutoExposureMethod),int32(PP.AutoExposureApplyPhysicalCameraExposure),PP.AutoExposureBias,PP.CameraISO,PP.CameraShutterSpeed,PP.DepthOfFieldFstop,PP.SceneColorTint.R,PP.SceneColorTint.G,PP.SceneColorTint.B);
  }
  if (Mode<=0) {
   if (Capture) { QueueProbe(Graph,V,Color,Color,T,Mode); QueueTexture(Graph,V,Color,V.UnscaledViewRect,TEXT("copy-target-baseline"),Mode); LastProbeMode=Mode; }
   return;
  }
  auto Desc = Color->Desc;
  Desc.Flags |= TexCreate_UAV;
  auto Out = Graph.CreateTexture(Desc, TEXT("LumaFlux.U0.Composite"));
  auto* P = Graph.AllocParameters<FLumaFluxInputCS::FParameters>();
  P->View = V.ViewUniformBuffer;
  P->InputColor = Color; P->InputDepth = T->SceneDepthTexture;
  P->InputNormal = T->GBufferATexture; P->InputMaterial = T->GBufferBTexture;
  P->InputBaseColor = T->GBufferCTexture; P->InputVelocity = T->GBufferVelocityTexture;
  P->Extent = Desc.Extent; P->Mode = Mode;
  P->Output = Graph.CreateUAV(Out);
  TShaderMapRef<FLumaFluxInputCS> Shader(GetGlobalShaderMap(V.GetFeatureLevel()));
  FComputeShaderUtils::AddPass(Graph, RDG_EVENT_NAME("LumaFlux.U0.InputComposite Mode=%d", Mode), Shader, P,
   FComputeShaderUtils::GetGroupCount(Desc.Extent, FIntPoint(8,8)));
  // Capture source and compute output BEFORE copy overwrites source; RDG tracks the read/write hazards.
  if (Capture) QueueProbe(Graph,V,Color,Out,T,Mode);
  AddCopyTexturePass(Graph, Out, Color);
  if (Capture) {
   QueueTexture(Graph,V,Color,V.UnscaledViewRect,TEXT("copy-target"),Mode);
   LastProbeMode=Mode;
  }
  if (Mode != LastLoggedMode) {
   UE_LOG(LogTemp, Display, TEXT("U0 INPUTS mode=%d color=%s depth=%s normal=%s material=%s base=%s velocity=%s rect=%s"), Mode,Color->Name,T->SceneDepthTexture->Name,T->GBufferATexture->Name,T->GBufferBTexture->Name,T->GBufferCTexture->Name,T->GBufferVelocityTexture->Name,*V.UnscaledViewRect.ToString());
   LastLoggedMode = Mode;
  }
  if (!bLogged) {
   UE_LOG(LogTemp, Display, TEXT("LumaFlux U0 RDG queued: extent=%dx%d color=%d depth=%d A=%d B=%d C=%d velocity=%d mode=%d cameraCut=%d"),
    Desc.Extent.X, Desc.Extent.Y, int32(Color->Desc.Format), int32(T->SceneDepthTexture->Desc.Format),
    int32(T->GBufferATexture->Desc.Format), int32(T->GBufferBTexture->Desc.Format), int32(T->GBufferCTexture->Desc.Format),
    int32(T->GBufferVelocityTexture->Desc.Format), Mode, int32(V.bCameraCut));
   bLogged = true;
  }
 }
 void SubscribeToPostProcessingPass(EPostProcessingPass Pass,const FSceneView& V,FPostProcessingPassDelegateArray& Callbacks,bool bEnabled) override {
  if (IsValidation() && Pass==EPostProcessingPass::Tonemap && bEnabled && V.Family->Views.Num()==1)
   Callbacks.Add(FPostProcessingPassDelegate::CreateRaw(this,&FLumaFluxViewExtension::AfterTonemap));
 }
private:
 static bool IsValidation() { return FParse::Param(FCommandLine::Get(),TEXT("U0Validate")); }
 static FString EvidenceDirectory() {
  FString Attempt;
  FParse::Value(FCommandLine::Get(),TEXT("U0Evidence="),Attempt);
  if(Attempt.IsEmpty()) Attempt=FString::Printf(TEXT("runtime-pid-%u"),FPlatformProcess::GetCurrentProcessId());
  const FString Dir=FPaths::Combine(FPaths::ProjectDir(),TEXT("Evidence"),FPaths::MakeValidFileName(Attempt));
  IFileManager::Get().MakeDirectory(*Dir,true);
  return Dir;
 }
 FScreenPassTexture AfterTonemap(FRDGBuilder& Graph,const FSceneView& V,const FPostProcessMaterialInputs& Inputs) {
  // Public helper preserves the last-pass OverrideOutput and array-slice semantics.
  FScreenPassTexture Result=Inputs.ReturnUntouchedSceneColorForPostProcessing(Graph);
  const int32 Mode=CVarMode.GetValueOnRenderThread();
  if (StableFrames>=8 && Mode!=LastTonemapMode && Result.IsValid()) {
   QueueTexture(Graph,V,Result.Texture,Result.ViewRect,TEXT("after-tonemap-output"),Mode);
   UE_LOG(LogTemp,Display,TEXT("U0 TONEMAP mode=%d frame=%u override=%d format=%d rect=%s"),Mode,V.Family->FrameNumber,int32(Inputs.OverrideOutput.IsValid()),int32(Result.Texture->Desc.Format),*Result.ViewRect.ToString());
   LastTonemapMode=Mode;
  }
  return Result;
 }
 void QueueProbe(FRDGBuilder& Graph,const FSceneView& V,FRDGTextureRef Color,FRDGTextureRef Out,const FSceneTextureUniformParameters* T,int32 Mode) {
  constexpr uint32 Bytes=144*8*sizeof(FVector4f);
  auto Buffer=Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f),144*8),TEXT("U0.SameFrameProbe"));
  auto* P=Graph.AllocParameters<FLumaFluxProbeCS::FParameters>();
  P->View=V.ViewUniformBuffer; P->SourceColor=Color; P->CompositeColor=Out;
  P->ProbeDepth=T->SceneDepthTexture; P->ProbeNormal=T->GBufferATexture; P->ProbeBase=T->GBufferCTexture;
  P->ProbeMaterial=T->GBufferBTexture; P->ProbeVelocity=T->GBufferVelocityTexture;
  const auto& R=V.UnscaledViewRect;
  P->ProbeRect=FIntVector4(R.Min.X,R.Min.Y,R.Width(),R.Height()); P->Samples=Graph.CreateUAV(Buffer);
  TShaderMapRef<FLumaFluxProbeCS> Shader(GetGlobalShaderMap(V.GetFeatureLevel()));
  FComputeShaderUtils::AddPass(Graph,RDG_EVENT_NAME("LumaFlux.U0.SameFrameProbe Mode=%d",Mode),Shader,P,FIntVector(18,1,1));
  FU0PendingProbe Item; Item.Mode=Mode; Item.Frame=V.Family->FrameNumber;
  Item.Readback=MakeUnique<FRHIGPUBufferReadback>(TEXT("U0.SameFrameProbe"));
  AddEnqueueCopyPass(Graph,Item.Readback.Get(),Buffer,Bytes);
  UE_LOG(LogTemp,Display,TEXT("U0 PROBE QUEUED mode=%d frame=%u rect=%s grid=16x9 sample=pixelCenter recordCount=8 float4 stride=128 bytes=%u source=%s out=%s"),Mode,Item.Frame,*R.ToString(),Bytes,Color->Name,Out->Name);
  Probes.Add(MoveTemp(Item));
 }
 void QueueTexture(FRDGBuilder& Graph,const FSceneView& V,FRDGTextureRef Texture,const FIntRect& Rect,const TCHAR* Stage,int32 Mode) {
  FU0PendingTexture Item; Item.Stage=Stage; Item.Mode=Mode; Item.Frame=V.Family->FrameNumber; Item.Size=Rect.Size(); Item.Format=Texture->Desc.Format;
  Item.Readback=MakeUnique<FRHIGPUTextureReadback>(TEXT("U0.ChainTexture"));
  AddEnqueueCopyPass(Graph,Item.Readback.Get(),Texture,FResolveRect(Rect));
  Textures.Add(MoveTemp(Item));
 }
 void DrainReadbacks() {
  for(int32 I=Probes.Num()-1;I>=0;--I) {
   auto& Q=Probes[I]; if(!Q.Readback->IsReady()) continue;
   constexpr uint32 Bytes=144*8*sizeof(FVector4f);
   const auto* Data=static_cast<const FVector4f*>(Q.Readback->Lock(Bytes));
   if(Data) {
    const FString RawPath=FPaths::Combine(EvidenceDirectory(),FString::Printf(TEXT("mode-%d-frame-%u-probe-f32x8x144.bin"),Q.Mode,Q.Frame));
    const bool Saved=FFileHelper::SaveArrayToFile(MakeArrayView(reinterpret_cast<const uint8*>(Data),int32(Bytes)),*RawPath);
    UE_LOG(LogTemp,Display,TEXT("U0 RAW PROBE mode=%d frame=%u saved=%d file=%s"),Q.Mode,Q.Frame,int32(Saved),*RawPath);
    FU0Range Ranges[8]; double MaxDelta=0, SumDelta=0, MaxExpectedError=0, SumExpectedError=0; int32 ValidPairs=0, ExpectedPairs=0;
    for(int32 S=0;S<144;++S) {
     for(int32 R=0;R<8;++R) Ranges[R].Add(Data[S*8+R]);
     const auto& A=Data[S*8]; const auto& B=Data[S*8+1];
     if(FMath::IsFinite(A.X)&&FMath::IsFinite(A.Y)&&FMath::IsFinite(A.Z)&&FMath::IsFinite(B.X)&&FMath::IsFinite(B.Y)&&FMath::IsFinite(B.Z)) {
      for(int32 C=0;C<3;++C) { const double D=FMath::Abs(double(B[C])-A[C]); MaxDelta=FMath::Max(MaxDelta,D); SumDelta+=D; }
      ++ValidPairs;
     }
     // Independent CPU arithmetic reference, with FP16 storage rounding still present in measured Out.
     if(Q.Mode==0||Q.Mode==5||Q.Mode==6) {
      const auto& E=Data[S*8+2]; const auto& Base=Data[S*8+4]; const auto& Mat=Data[S*8+7];
      const float Weights[3]={0.04f,0.01f,0.005f}; bool Finite=true; double SampleMax=0,SampleSum=0;
      for(int32 C=0;C<3;++C) {
       double Expected=A[C];
       if(Q.Mode==5) Expected=double(A[C])*E.Y*E.X;
       if(Q.Mode==6 && E.Z>0 && Mat.Z==1) Expected+=double(Base[C])*(1-Mat.W)*Weights[C]*E.X;
       const double Error=FMath::Abs(double(B[C])-Expected);
       Finite &= FMath::IsFinite(Error);
       if(FMath::IsFinite(Error)) { SampleMax=FMath::Max(SampleMax,Error); SampleSum+=Error; }
      }
      if(Finite) { ++ExpectedPairs; MaxExpectedError=FMath::Max(MaxExpectedError,SampleMax); SumExpectedError+=SampleSum; }
     }
    }
    Q.Readback->Unlock();
    const TCHAR* Labels[]={TEXT("scene-input"),TEXT("compute-out"),TEXT("exposure-pre_inv_deviceZ_linearCm"),TEXT("decoded-normal"),TEXT("decoded-base"),TEXT("raw-material"),TEXT("encoded-velocity"),TEXT("decoded-velocity_shadingModel_metallic")};
    for(int32 R=0;R<8;++R) Ranges[R].Log(Labels[R],Q.Mode,Q.Frame,R);
    UE_LOG(LogTemp,Display,TEXT("U0 SAME FRAME DELTA mode=%d frame=%u pairs=%d maxAbsRGB=%g meanAbsRGB=%g (mode5=HDR roundtrip; mode6=synthetic addition; mode0=identity)"),Q.Mode,Q.Frame,ValidPairs,MaxDelta,ValidPairs?SumDelta/(3*ValidPairs):0);
    if(Q.Mode==0||Q.Mode==5||Q.Mode==6) UE_LOG(LogTemp,Display,TEXT("U0 CPU EXPECTED mode=%d frame=%u pairs=%d maxAbsErrorRGB=%g meanAbsErrorRGB=%g includes-FP16-rounding=1 (numeric evidence, not image acceptance)"),Q.Mode,Q.Frame,ExpectedPairs,MaxExpectedError,ExpectedPairs?SumExpectedError/(3*ExpectedPairs):0);
   } else UE_LOG(LogTemp,Error,TEXT("U0 probe Lock failed mode=%d frame=%u"),Q.Mode,Q.Frame);
   Probes.RemoveAt(I);
  }
  for(int32 I=Textures.Num()-1;I>=0;--I) {
   auto& Q=Textures[I]; if(!Q.Readback->IsReady()) continue;
   int32 Pitch=0,Height=0; const auto* Data=static_cast<const uint8*>(Q.Readback->Lock(Pitch,&Height));
   const bool Supported=Q.Format==PF_FloatRGBA||Q.Format==PF_B8G8R8A8||Q.Format==PF_R8G8B8A8||Q.Format==PF_A2B10G10R10;
   FU0Range Range;
   if(Data && Supported && Pitch>=Q.Size.X && Height>=Q.Size.Y) {
    for(int32 Y=0;Y<Q.Size.Y;Y+=8) for(int32 X=0;X<Q.Size.X;X+=8) {
     const int32 Pixel=Y*Pitch+X; FVector4f C;
     if(Q.Format==PF_FloatRGBA) { const FLinearColor L=reinterpret_cast<const FFloat16Color*>(Data)[Pixel].GetFloats(); C=FVector4f(L.R,L.G,L.B,L.A); }
     else if(Q.Format==PF_A2B10G10R10) { const uint32 B=reinterpret_cast<const uint32*>(Data)[Pixel]; C=FVector4f((B&1023)/1023.f,((B>>10)&1023)/1023.f,((B>>20)&1023)/1023.f,(B>>30)/3.f); }
     else { const uint8* B=Data+Pixel*4; C=Q.Format==PF_B8G8R8A8?FVector4f(B[2]/255.f,B[1]/255.f,B[0]/255.f,B[3]/255.f):FVector4f(B[0]/255.f,B[1]/255.f,B[2]/255.f,B[3]/255.f); }
     Range.Add(C);
    }
   }
   if(Data) Q.Readback->Unlock();
   UE_LOG(LogTemp,Display,TEXT("U0 TEXTURE stage=%s mode=%d frame=%u format=%d size=%dx%d pitch=%d height=%d lockOK=%d supported=%d (format-native values; no added gamma/exposure)"),*Q.Stage,Q.Mode,Q.Frame,int32(Q.Format),Q.Size.X,Q.Size.Y,Pitch,Height,int32(Data!=nullptr),int32(Supported));
   Range.Log(*Q.Stage,Q.Mode,Q.Frame);
   Textures.RemoveAt(I);
  }
 }
 FLumaFluxU1Pipeline U1;
 bool bLogged=false;
 int32 LastLoggedMode=-1,LastProbeMode=-1,LastTonemapMode=-1,StableMode=-1,StableFrames=0;
 TArray<FU0PendingProbe> Probes;
 TArray<FU0PendingTexture> Textures;

};
class FLumaFluxGIModule final : public IModuleInterface {
 TSharedPtr<FLumaFluxViewExtension, ESPMode::ThreadSafe> Extension;
 FDelegateHandle EngineInitHandle;
 TSharedPtr<FLFWorldChanges, ESPMode::ThreadSafe> WorldChanges;
 void RegisterExtension() {
  Extension = FSceneViewExtensions::NewExtension<FLumaFluxViewExtension>();
  if (FParse::Param(FCommandLine::Get(),TEXT("LFWorldGI")))
   WorldChanges=FSceneViewExtensions::NewExtension<FLFWorldChanges>();
 }
public:
 void StartupModule() override {
  AddShaderSourceDirectoryMapping(TEXT("/LumaFluxGI"), FPaths::Combine(IPluginManager::Get().FindPlugin(TEXT("LumaFluxGI"))->GetBaseDir(), TEXT("Shaders")));
  const bool bGeometry=FParse::Param(FCommandLine::Get(),TEXT("LFGeometry"));
  const bool bFiltering=FParse::Param(FCommandLine::Get(),TEXT("LFLumenPatch"));
  const bool bRays=FParse::Param(FCommandLine::Get(),TEXT("LFRays"));
  const bool bWaves=FParse::Param(FCommandLine::Get(),TEXT("LFWaves"));
  const bool bHistory=FParse::Param(FCommandLine::Get(),TEXT("LFHistory"));
  const bool bFusion=FParse::Param(FCommandLine::Get(),TEXT("LFFusion"));
  const bool bCacheOnly=FParse::Param(FCommandLine::Get(),TEXT("LFCacheOnly"));
  if((bFusion && (!bRays || bHistory || bWaves)) || (bCacheOnly && !bFusion))
   UE_LOG(LogTemp,Fatal,TEXT("Use the LumaFlux combined launcher."));
  if(bHistory && (!bRays || bWaves))
   UE_LOG(LogTemp,Fatal,TEXT("Use LumenHistory.cmd to run the history experiment."));
  const bool bWaveAudit=FParse::Param(FCommandLine::Get(),TEXT("LFWaveAudit"));
  if((bWaves && !bRays) || (bWaveAudit && !bWaves))
   UE_LOG(LogTemp,Fatal,TEXT("Use LumenWaves.cmd to run the screen trace scheduler."));
  if(bGeometry || bFiltering || bRays) {
   const TCHAR* Cache=FParse::Param(FCommandLine::Get(),TEXT("LFWorldGI"))?TEXT("Intermediate/LFWorld/Lumen"):
    bFusion?TEXT("Intermediate/LFFusion/Lumen"):bHistory?TEXT("Intermediate/LFHistory/Lumen"):bWaveAudit?TEXT("Intermediate/LFWaveAudit/Lumen"):bWaves?TEXT("Intermediate/LFWaves/Lumen"):
    bRays?TEXT("Intermediate/LFRays/Lumen"):bGeometry?TEXT("Intermediate/LFGeometry/Lumen"):TEXT("Intermediate/LFLumen/Lumen");
   const FString Local=FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()/Cache);
   const TCHAR* Target=bRays?TEXT("LumenScreenProbeImportanceSampling.usf"):bGeometry?TEXT("LumenScreenProbeGather.usf"):TEXT("LumenScreenProbeFiltering.usf");
   if(int(bGeometry)+int(bFiltering)+int(bRays)!=1 || !FParse::Param(FCommandLine::Get(),TEXT("LFLumen")) || !FPaths::FileExists(Local/Target))
    UE_LOG(LogTemp,Fatal,TEXT("Use the Lumen launcher to prepare the local shader."));
   AddShaderSourceDirectoryMapping(TEXT("/Engine/Private/Lumen"),Local);
   UE_LOG(LogTemp,Display,TEXT("LF LUMEN mapping=%s"),*Local);
   if(bGeometry) UE_LOG(LogTemp,Display,TEXT("LF GEOMETRY enabled"));
   if(bRays) UE_LOG(LogTemp,Display,TEXT("LF RAYS enabled"));
   if(bHistory) UE_LOG(LogTemp,Display,TEXT("LF HISTORY enabled"));
   if(bFusion) UE_LOG(LogTemp,Display,TEXT("LF FUSION cacheOnly=%d"),int(bCacheOnly));
   if(bWaves) UE_LOG(LogTemp,Display,TEXT("LF WAVES audit=%d"),int(bWaveAudit));
  }
  // 只有显式启动实验时才覆盖当前进程内的 SSRT 虚拟子目录。未带参数即使用安装版原文件。
  if(FParse::Param(FCommandLine::Get(),TEXT("LumaNative"))) {
   const FString Local=FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()/TEXT("Intermediate/LumaNative/SSRT"));
   if(!FPaths::FileExists(Local/TEXT("SSRTDiffuseIndirect.usf")))
    UE_LOG(LogTemp,Fatal,TEXT("Missing LumaFlux native cache. Run Scripts/PrepareNative.py first."));
   AddShaderSourceDirectoryMapping(TEXT("/Engine/Private/SSRT"),Local);
   UE_LOG(LogTemp,Display,TEXT("LUMA NATIVE mapping=%s"),*Local);
  }
  // PostConfigInit registers global shaders early, but GEngine does not exist yet.
  if (GEngine) RegisterExtension();
  else EngineInitHandle = FCoreDelegates::GetOnPostEngineInit().AddRaw(this, &FLumaFluxGIModule::RegisterExtension);
 }
 void ShutdownModule() override {
  FCoreDelegates::GetOnPostEngineInit().Remove(EngineInitHandle);
  Extension.Reset();
  WorldChanges.Reset();
 }
};
IMPLEMENT_MODULE(FLumaFluxGIModule, LumaFluxGI);
