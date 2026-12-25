#pragma once

DECLARE_GPU_STAT(LumaFluxGIPyramid);
static TAutoConsoleVariable<int32> GITracePath(TEXT("r.LumaFluxGI.TracePath"),0,
 TEXT("0 original, 1 projected, 2 projected + hierarchical Z"),ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> GITraceSample(TEXT("r.LumaFluxGI.TraceSample"),0,
 TEXT("Change to a new positive serial for one instrumented trace frame. Results in log."),ECVF_RenderThreadSafe);

class FEmberReduceCS : public FGlobalShader {
 DECLARE_GLOBAL_SHADER(FEmberReduceCS);
 SHADER_USE_PARAMETER_STRUCT(FEmberReduceCS,FGlobalShader);
 BEGIN_SHADER_PARAMETER_STRUCT(FParameters,)
  SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture2D<float>,ParentDepth)
  SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>,NearestZ)
  SHADER_PARAMETER(FIntPoint,ParentSize)
  SHADER_PARAMETER(FIntPoint,LevelSize)
 END_SHADER_PARAMETER_STRUCT()
 static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& P) { return IsFeatureLevelSupported(P.Platform,ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FEmberReduceCS,"/LumaFluxGI/TracePyramid.usf","ReduceCS",SF_Compute);

static FRDGTextureRef MakeTracePyramid(FRDGBuilder& Graph,const FSceneView& V,FRDGTextureRef Depth) {
 RDG_EVENT_SCOPE_STAT(Graph,LumaFluxGIPyramid,"LumaFlux GI Pyramid");
 // 从 2x2 到 128x128。只在启用分层遍历时分配资源和录制命令。
 constexpr uint8 Levels=7;
 const auto Size=Depth->Desc.Extent;
 const FIntPoint Base(Align(Size.X,128)/2,Align(Size.Y,128)/2);
 auto Z=Graph.CreateTexture(FRDGTextureDesc::Create2D(Base,PF_R32_FLOAT,FClearValueBinding::None,
  TexCreate_ShaderResource|TexCreate_UAV,Levels),TEXT("LumaFlux.GI.NearestDepth"));
 TShaderMapRef<FEmberReduceCS> Shader(GetGlobalShaderMap(V.GetFeatureLevel()));
 FIntPoint Parent=Size;
 for(uint8 Mip=0;Mip<Levels;++Mip) {
  auto* P=Graph.AllocParameters<FEmberReduceCS::FParameters>();
  P->ParentDepth=Graph.CreateSRV(FRDGTextureSRVDesc::CreateForMipLevel(Mip ? Z:Depth,Mip ? Mip-1:0));
  P->NearestZ=Graph.CreateUAV(FRDGTextureUAVDesc(Z,Mip));
  P->ParentSize=Parent;
  P->LevelSize=FIntPoint(Base.X>>Mip,Base.Y>>Mip);
  FComputeShaderUtils::AddPass(Graph,RDG_EVENT_NAME("LumaFlux GI max Z mip %d",Mip),Shader,P,
   FComputeShaderUtils::GetGroupCount(P->LevelSize,FIntPoint(8,8)));
  Parent=P->LevelSize;
 }
 return Z;
}

// 独立插桩帧使用分桶原子计数并异步回读。普通性能采样使用不包含计数代码的 Shader。
class FEmberTraceCounters {
 static constexpr uint32 Buckets=256, Fields=12, Bytes=Buckets*Fields*sizeof(uint32);
 TUniquePtr<FRHIGPUBufferReadback> Pending;
 int32 Serial=0, Path=0;
 uint32 Frame=0;
public:
 FRDGBufferRef Begin(FRDGBuilder& Graph,int32 CurrentPath,uint32 CurrentFrame) {
  if(Pending && Pending->IsReady()) {
   const uint32* Data=static_cast<const uint32*>(Pending->Lock(Bytes));
   if(Data) {
    uint64 S[Fields]={};
    for(uint32 I=0;I<Buckets*Fields;++I) S[I%Fields]+=Data[I];
    Pending->Unlock();
    UE_LOG(LogTemp,Display,TEXT("GI TRACE serial=%d path=%d frame=%u rays=%llu hits=%llu outside=%llu exhausted=%llu rejected=%llu steps=%llu refine=%llu repeated=%llu groups=%llu skipped=%llu candidates=%llu fineLoads=%llu"),
     Serial,Path,Frame,S[0],S[1],S[2],S[3],S[4],S[5],S[6],S[7],S[8],S[9],S[10],S[11]);
   }
   Pending.Reset();
  }
  const int32 Request=GITraceSample.GetValueOnRenderThread();
  if(Pending || Request<=0 || Request==Serial) return nullptr;
  Serial=Request; Path=CurrentPath; Frame=CurrentFrame;
  auto Buffer=Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32),Buckets*Fields),TEXT("LumaFlux.TraceCounters"));
  AddClearUAVPass(Graph,Graph.CreateUAV(Buffer),0u);
  return Buffer;
 }
 void Queue(FRDGBuilder& Graph,FRDGBufferRef Buffer) {
  Pending=MakeUnique<FRHIGPUBufferReadback>(TEXT("LumaFlux.TraceCounters"));
  AddEnqueueCopyPass(Graph,Pending.Get(),Buffer,Bytes);
 }
};
