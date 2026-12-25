#include "U1Validation.h"
#include "ProfilingDebugging/RealtimeGPUProfiler.h"
#include "TracePyramid.h"

DECLARE_GPU_STAT(LumaFluxGITrace);
DECLARE_GPU_STAT(LumaFluxGIUpsample);
DECLARE_GPU_STAT(LumaFluxGITemporal);
DECLARE_GPU_STAT(LumaFluxGISpatial);
DECLARE_GPU_STAT(LumaFluxGIComposite);
DECLARE_GPU_STAT(LumaFluxGICopy);
// UE5.8.4 public C++ adapter; private .ush layout remains version-coupled.
static TAutoConsoleVariable<int32> U1Sequence(TEXT("r.LumaFluxGI.SequenceIndex"),-1,TEXT("-1=frame index; >=0 freezes trace sequence for controlled validation"),ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> U1Rays(TEXT("r.LumaFluxGI.Rays"),8,TEXT("basic cosine hemisphere ray count"),ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> U1Steps(TEXT("r.LumaFluxGI.Steps"),32,TEXT("basic world steps; not DDA"),ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> U1Distance(TEXT("r.LumaFluxGI.DistanceCm"),800,TEXT("basic max ray length in UE cm"),ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> U1Thickness(TEXT("r.LumaFluxGI.ThicknessCm"),7.5f,TEXT("basic hit slab in UE cm"),ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> U1Weight(TEXT("r.LumaFluxGI.HistoryWeight"),.9f,TEXT("0=spatial-only; maximum .95"),ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> U1Strength(TEXT("r.LumaFluxGI.Strength"),1,TEXT("indirect composite strength"),ECVF_RenderThreadSafe);
class FLumaFluxU1CS : public FGlobalShader {
 DECLARE_GLOBAL_SHADER(FLumaFluxU1CS);
 SHADER_USE_PARAMETER_STRUCT(FLumaFluxU1CS,FGlobalShader);
 class FTracePath : SHADER_PERMUTATION_INT("GI_TRACE_PATH",3);
 class FMeasure : SHADER_PERMUTATION_BOOL("GI_TRACE_STATS");
 using FPermutationDomain=TShaderPermutationDomain<FTracePath,FMeasure>;
 BEGIN_SHADER_PARAMETER_STRUCT(FParameters,)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float>,TraceHiZ)
  SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>,TraceStats)
  SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters,View)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D,InputColor)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D,InputDepth)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D,InputNormal)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D,InputMaterial)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D,InputBaseColor)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D,InputVelocity)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D,RawGI)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D,TemporalGI)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D,OldGI)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D,OldGeometry)
  SHADER_PARAMETER_RDG_TEXTURE(Texture2D,OldMeta)
  SHADER_PARAMETER(FIntPoint,Extent)
  SHADER_PARAMETER(int32,Stage)
  SHADER_PARAMETER(int32,Mode)
  SHADER_PARAMETER(int32,Rays)
  SHADER_PARAMETER(int32,Steps)
  SHADER_PARAMETER(int32,FrameIndex)
  SHADER_PARAMETER(int32,Diagnostics)
  SHADER_PARAMETER(int32,HistoryValid)
  SHADER_PARAMETER(int32,ValidationCase)
  SHADER_PARAMETER(int32,CameraCut)
  SHADER_PARAMETER(FVector4f,TruthCurrent)
  SHADER_PARAMETER(FVector4f,TruthPrevious)
  SHADER_PARAMETER(float,DistanceCm)
  SHADER_PARAMETER(float,ThicknessCm)
  SHADER_PARAMETER(float,HistoryWeight)
  SHADER_PARAMETER(float,Strength)
  SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>,OutReprojection)
  SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>,OutGI)
  SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>,OutGeometry)
  SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>,OutMeta)
  SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>,Output)
 END_SHADER_PARAMETER_STRUCT()
 static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& P) { return IsFeatureLevelSupported(P.Platform,ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FLumaFluxU1CS,"/LumaFluxGI/U1GI.usf","MainCS",SF_Compute);

class FLumaFluxU1Pipeline {
 struct FHistory {
  TRefCountPtr<IPooledRenderTarget> GI,Geometry,Meta;
  FIntPoint Extent=FIntPoint::ZeroValue;
  FIntRect UnscaledRect;
  uint32 Frame=0;
  int32 Mode=-1,Rays=0,Steps=0,Path=-1;
  float Distance=0,Thickness=0;
  FMatrix NoAAViewProjection=FMatrix::Identity;
  FVector KnownPoint=FVector::ZeroVector;
 };
 TMap<uint32,TUniquePtr<FHistory>> Histories;
 FLumaFluxU1Validation Validation;
 FEmberTraceCounters Counters;
public:
 void Reset() { Histories.Empty(); }
 void Add(FRDGBuilder& Graph,const FSceneView& V,const FSceneTextureUniformParameters* T,int32 Mode) {
  const uint32 Frame=V.Family->FrameNumber,Key=V.GetViewKey();
  // Retire closed view states; no cross-view reuse and no unbounded editor-view history growth.
  for(auto It=Histories.CreateIterator();It;++It) if(Frame-It.Value()->Frame>120) It.RemoveCurrent();
  auto& Slot=Histories.FindOrAdd(Key); if(!Slot) Slot=MakeUnique<FHistory>();
  FHistory& H=*Slot;
  const FIntPoint Size=T->SceneColorTexture->Desc.Extent;
  const bool RawOnly=Mode==9, HalfResolution=Mode==10;
  const bool Capture=Validation.Begin(V,Size);
  const int32 Path=FMath::Clamp(GITracePath.GetValueOnRenderThread(),0,2);
  auto Stats=Counters.Begin(Graph,Path,Frame);
  auto Pyramid=Path==2 ? MakeTracePyramid(Graph,V,T->SceneDepthTexture):nullptr;
  const int32 Rays=FMath::Clamp(U1Rays.GetValueOnRenderThread(),1,64),Steps=FMath::Clamp(U1Steps.GetValueOnRenderThread(),1,256);
  const float Distance=FMath::Clamp(U1Distance.GetValueOnRenderThread(),.001f,100000.f),Thickness=FMath::Clamp(U1Thickness.GetValueOnRenderThread(),.001f,1000.f);
  const bool Valid=V.State && H.GI && H.Geometry && H.Meta && !V.bCameraCut && H.Frame+1==Frame && H.Extent==Size && H.UnscaledRect==V.UnscaledViewRect
   && H.Mode==Mode && H.Path==Path && H.Rays==Rays && H.Steps==Steps && H.Distance==Distance && H.Thickness==Thickness;
  const FVector Point(U1PointX.GetValueOnRenderThread(),U1PointY.GetValueOnRenderThread(),U1PointZ.GetValueOnRenderThread());
  const FMatrix NoAA=V.ViewMatrices.GetWorldToView()*V.ViewMatrices.GetViewToClipNoAA();
  auto NDC=[](const FMatrix& M,const FVector& W) {
   const FVector4 C=M.TransformFVector4(FVector4(W,1));
   return C.W>0 ? FVector4f(float(C.X/C.W),float(C.Y/C.W),float(C.Z/C.W),1):FVector4f(0,0,0,0);
  };
  const FVector4f Current=NDC(NoAA,Point),Previous=NDC(H.NoAAViewProjection,H.KnownPoint);
  auto Make=[&](const TCHAR* Name,EPixelFormat Format,FIntPoint E) {
   return Graph.CreateTexture(FRDGTextureDesc::Create2D(E,Format,FClearValueBinding::Black,TexCreate_ShaderResource|TexCreate_UAV),Name);
  };
  FRDGTextureRef Color=T->SceneColorTexture;
  auto Raw=Make(TEXT("LumaFlux.U1.Raw"),PF_FloatRGBA,Size);
  const FIntPoint TraceSize=HalfResolution ? FIntPoint((Size.X+1)/2,(Size.Y+1)/2):Size;
  auto Trace=HalfResolution ? Make(TEXT("LumaFlux.GI.HalfTrace"),PF_FloatRGBA,TraceSize):Raw;
  auto Temporal=Make(TEXT("LumaFlux.U1.Temporal"),PF_FloatRGBA,Size);
  auto Filtered=Make(TEXT("LumaFlux.U1.Filtered"),PF_FloatRGBA,Size);
  auto Geometry=Make(TEXT("LumaFlux.U1.Geometry"),PF_A32B32G32R32F,Size);
  auto Meta=Make(TEXT("LumaFlux.U1.Meta"),PF_A32B32G32R32F,FIntPoint(8,1));
  auto Fixture=Make(TEXT("LumaFlux.U1.SyntheticEnergy"),PF_A32B32G32R32F,FIntPoint(8,1));
  auto Reprojection=Make(TEXT("LumaFlux.U1.Reprojection"),PF_A32B32G32R32F,Capture ? Size:FIntPoint(1,1));
  auto Desc=Color->Desc; Desc.Flags|=TexCreate_UAV;
  auto Composite=Graph.CreateTexture(Desc,TEXT("LumaFlux.U1.Composite"));
  auto OldGI=Valid ? Graph.RegisterExternalTexture(H.GI):Color;
  auto OldGeometry=Valid ? Graph.RegisterExternalTexture(H.Geometry):Color;
  auto OldMeta=Valid ? Graph.RegisterExternalTexture(H.Meta):Color;
  // 5 restores the half-resolution trace before the temporal pass reads it.
  for(int32 Stage:{0,5,1,2,3,4}) {
   if((Stage==5&&!HalfResolution)||(Stage==4&&!Capture)||(RawOnly&&(Stage==1||Stage==2))) continue;
   auto* P=Graph.AllocParameters<FLumaFluxU1CS::FParameters>();
   FLumaFluxU1CS::FPermutationDomain Permutation;
   Permutation.Set<FLumaFluxU1CS::FTracePath>(Stage==0 ? Path:0);
   Permutation.Set<FLumaFluxU1CS::FMeasure>(Stage==0 && Stats!=nullptr);
   TShaderMapRef<FLumaFluxU1CS> Shader(GetGlobalShaderMap(V.GetFeatureLevel()),Permutation);
   if(Stage==0 && Pyramid) P->TraceHiZ=Pyramid;
   if(Stage==0 && Stats) P->TraceStats=Graph.CreateUAV(Stats);
   P->View=V.ViewUniformBuffer; P->InputColor=Color; P->InputDepth=T->SceneDepthTexture;
   P->InputNormal=T->GBufferATexture; P->InputMaterial=T->GBufferBTexture;
   P->InputBaseColor=T->GBufferCTexture; P->InputVelocity=T->GBufferVelocityTexture;
   P->RawGI=Stage==5 ? Trace:(Stage==1 ? Raw:Color);
   P->TemporalGI=Stage==2 ? Temporal:(Stage==3 ? (RawOnly ? Raw:Filtered):Color);
   P->OldGI=OldGI; P->OldGeometry=OldGeometry; P->OldMeta=OldMeta;
   P->Extent=Stage==4 ? FIntPoint(8,1):(Stage==0 ? TraceSize:Size); P->Stage=Stage; P->Mode=Mode; P->Rays=Rays; P->Steps=Steps;
   P->ValidationCase=U1Case.GetValueOnRenderThread(); P->CameraCut=V.bCameraCut;
   P->TruthCurrent=Current; P->TruthPrevious=Previous;
   P->Diagnostics=Capture && Stage==1;
   P->OutReprojection=Graph.CreateUAV((Capture && Stage==1) ? Reprojection:Make(TEXT("LumaFlux.U1.ScratchReprojection"),PF_A32B32G32R32F,FIntPoint(1,1)));
   P->FrameIndex=U1Sequence.GetValueOnRenderThread()>=0 ? U1Sequence.GetValueOnRenderThread():int32(Frame); P->HistoryValid=Valid; P->DistanceCm=Distance; P->ThicknessCm=Thickness;
   P->HistoryWeight=FMath::Clamp(U1Weight.GetValueOnRenderThread(),0.f,.95f);
   P->Strength=FMath::Clamp(U1Strength.GetValueOnRenderThread(),0.f,4.f);
   // Stage is runtime-uniform: bind initialized, distinct scratch outputs for inactive UAVs.
   auto ScratchGI=Stage==3 ? Make(TEXT("LumaFlux.U1.ScratchGI"),PF_FloatRGBA,Size):nullptr;
   P->OutGI=Graph.CreateUAV(Stage==4 ? Fixture:(Stage==0 ? Trace:(Stage==5 ? Raw:(Stage==1 ? Temporal:(Stage==2 ? Filtered:ScratchGI)))));
   P->OutGeometry=Graph.CreateUAV(Stage==1 ? Geometry:Make(TEXT("LumaFlux.U1.ScratchGeometry"),PF_A32B32G32R32F,Size));
   P->OutMeta=Graph.CreateUAV(Stage==1 ? Meta:Make(TEXT("LumaFlux.U1.ScratchMeta"),PF_A32B32G32R32F,FIntPoint(8,1)));
   P->Output=Graph.CreateUAV(Stage==3 ? Composite:Make(TEXT("LumaFlux.U1.ScratchComposite"),PF_FloatRGBA,Size));
   const auto Dispatch=[&] {
    FComputeShaderUtils::AddPass(Graph,RDG_EVENT_NAME("LumaFlux.GI Mode=%d Stage=%d",Mode,Stage),Shader,P,FComputeShaderUtils::GetGroupCount(P->Extent,FIntPoint(8,8)));
   };
   switch(Stage) {
    case 0: { RDG_EVENT_SCOPE_STAT(Graph,LumaFluxGITrace,"LumaFlux GI Trace"); Dispatch(); break; }
    case 5: { RDG_EVENT_SCOPE_STAT(Graph,LumaFluxGIUpsample,"LumaFlux GI Upsample"); Dispatch(); break; }
    case 1: { RDG_EVENT_SCOPE_STAT(Graph,LumaFluxGITemporal,"LumaFlux GI Temporal"); Dispatch(); break; }
    case 2: { RDG_EVENT_SCOPE_STAT(Graph,LumaFluxGISpatial,"LumaFlux GI Spatial"); Dispatch(); break; }
    case 3: { RDG_EVENT_SCOPE_STAT(Graph,LumaFluxGIComposite,"LumaFlux GI Composite"); Dispatch(); break; }
    default: Dispatch(); break;
   }
   if(Stage==0 && Stats) Counters.Queue(Graph,Stats);
  }
  if(Capture) {
   Validation.Queue(Graph,V,Color,TEXT("source")); Validation.Queue(Graph,V,Raw,TEXT("raw-physical"));
   Validation.Queue(Graph,V,Temporal,TEXT("temporal-physical-validity-alpha")); Validation.Queue(Graph,V,Filtered,TEXT("filtered-physical"));
   Validation.Queue(Graph,V,Composite,TEXT("composite-preexposed")); Validation.Queue(Graph,V,Geometry,TEXT("geometry-normal-deviceZ"));
   Validation.Queue(Graph,V,Meta,TEXT("meta-rect-exposure-jitter")); Validation.Queue(Graph,V,Reprojection,TEXT("reprojection-pixel-valid-depthKnown"));
   Validation.Queue(Graph,V,Fixture,TEXT("synthetic-finite-energy"));
   Validation.Queue(Graph,V,Valid ? OldGI:Raw,TEXT("previous-physical"));
   Validation.Queue(Graph,V,Valid ? OldMeta:Meta,TEXT("previous-meta"));
  }
  {
   RDG_EVENT_SCOPE_STAT(Graph,LumaFluxGICopy,"LumaFlux GI Copy");
   AddCopyTexturePass(Graph,Composite,Color);
  }
  // Persist unfiltered temporal estimates and geometry; RDG refs never survive the graph.
  if(!RawOnly) {
   Graph.QueueTextureExtraction(Temporal,&H.GI);
   Graph.QueueTextureExtraction(Geometry,&H.Geometry);
   Graph.QueueTextureExtraction(Meta,&H.Meta);
  }
  H.Extent=Size; H.UnscaledRect=V.UnscaledViewRect; H.Frame=Frame; H.Mode=Mode;
  H.Rays=Rays; H.Steps=Steps; H.Distance=Distance; H.Thickness=Thickness; H.Path=Path;
  H.NoAAViewProjection=NoAA; H.KnownPoint=Point;
  if(!Valid) UE_LOG(LogTemp,Display,TEXT("U1 history reset key=%u frame=%u cut=%d state=%d extent=%dx%d rect=%s mode=%d"),Key,Frame,int32(V.bCameraCut),int32(V.State!=nullptr),Size.X,Size.Y,*V.UnscaledViewRect.ToString(),Mode);
 }
};
