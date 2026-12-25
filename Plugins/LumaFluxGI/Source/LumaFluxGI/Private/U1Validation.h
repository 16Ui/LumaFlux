// Opt-in, bounded raw GPU evidence. No UE launch or validation runs at source preparation time.
static TAutoConsoleVariable<int32> U1CaptureSerial(TEXT("r.LumaFluxGI.CaptureSerial"),0,TEXT("U1Validate only: increment for a same-frame capture"),ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> U1CaptureExpectedHeight(TEXT("r.LumaFluxGI.CaptureExpectedHeight"),0,TEXT("U1Validate only: wait for this effective viewport height before capturing"),ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> U1Case(TEXT("r.LumaFluxGI.ValidationCase"),-1,TEXT("U1Validate scenario tag, not a result"),ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> U1PointX(TEXT("r.LumaFluxGI.TruthX"),0,TEXT("Known rigid surface world point cm"),ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> U1PointY(TEXT("r.LumaFluxGI.TruthY"),0,TEXT("Known rigid surface world point cm"),ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> U1PointZ(TEXT("r.LumaFluxGI.TruthZ"),150,TEXT("Known rigid surface world point cm"),ECVF_RenderThreadSafe);
class FLumaFluxU1Validation {
 struct FPending {
  FString Label; int32 Serial; uint32 Frame,Key; FIntPoint Size; EPixelFormat Format;
  TUniquePtr<FRHIGPUTextureReadback> Readback;
 };
 TArray<FPending> Pending;
 TMap<uint32,int32> LastSerialByKey;
 int32 CurrentSerial=0,Captures=0;
 FString Directory() const {
  FString Attempt; FParse::Value(FCommandLine::Get(),TEXT("U1Evidence="),Attempt);
  if(Attempt.IsEmpty()) Attempt=FString::Printf(TEXT("u1-pid-%u"),FPlatformProcess::GetCurrentProcessId());
  FString Dir=FPaths::Combine(FPaths::ProjectDir(),TEXT("Evidence"),FPaths::MakeValidFileName(Attempt));
  IFileManager::Get().MakeDirectory(*Dir,true); return Dir;
 }
public:
 static bool Enabled() { return FParse::Param(FCommandLine::Get(),TEXT("U1Validate")); }
 void Drain() {
  for(int32 I=Pending.Num()-1;I>=0;--I) {
   auto& Q=Pending[I]; if(!Q.Readback->IsReady()) continue;
   int32 Pitch=0,Height=0; const uint8* Data=static_cast<const uint8*>(Q.Readback->Lock(Pitch,&Height));
   const int32 Bpp=Q.Format==PF_FloatRGBA ? 8:(Q.Format==PF_A32B32G32R32F ? 16:0);
   bool Saved=false;
   const FString Stem=FPaths::Combine(Directory(),FString::Printf(TEXT("serial-%02d-frame-%u-key-%u-%s"),Q.Serial,Q.Frame,Q.Key,*Q.Label));
   if(Data && Bpp && Pitch>=Q.Size.X && Height>=Q.Size.Y) {
    TArray<uint8> Bytes; Bytes.SetNumUninitialized(Q.Size.X*Q.Size.Y*Bpp);
    for(int32 Y=0;Y<Q.Size.Y;++Y) FMemory::Memcpy(Bytes.GetData()+Y*Q.Size.X*Bpp,Data+Y*Pitch*Bpp,Q.Size.X*Bpp);
    Saved=FFileHelper::SaveArrayToFile(Bytes,*(Stem+TEXT(".bin")));
   }
   if(Data) Q.Readback->Unlock();
   FString Meta=FString::Printf(TEXT("{\"serial\":%d,\"frame\":%u,\"view_key\":%u,\"width\":%d,\"height\":%d,\"format_id\":%d,\"bytes_per_pixel\":%d,\"row_pitch_pixels\":%d,\"saved\":%s,\"encoding\":\"little-endian RGBA half4 or float4, tightly packed rows\"}\n"),Q.Serial,Q.Frame,Q.Key,Q.Size.X,Q.Size.Y,int32(Q.Format),Bpp,Pitch,Saved?TEXT("true"):TEXT("false"));
   FFileHelper::SaveStringToFile(Meta,*(Stem+TEXT(".json")));
   UE_LOG(LogTemp,Display,TEXT("U1 RAW label=%s serial=%d frame=%u saved=%d format=%d size=%dx%d file=%s.bin pending=%d"),*Q.Label,Q.Serial,Q.Frame,int32(Saved),int32(Q.Format),Q.Size.X,Q.Size.Y,*Stem,Pending.Num()-1);
   Pending.RemoveAt(I);
  }
 }
 bool Begin(const FSceneView& V,FIntPoint Size) {
  Drain(); const int32 Serial=U1CaptureSerial.GetValueOnRenderThread();
  if(!Enabled() || Serial<=0 || Serial==LastSerialByKey.FindRef(V.GetViewKey()) || Captures>=32) return false;
  const int32 ExpectedHeight=U1CaptureExpectedHeight.GetValueOnRenderThread();
  if(ExpectedHeight>0 && V.UnscaledViewRect.Height()!=ExpectedHeight) return false;
  if(Size.X>1280 || Size.Y>720 || Pending.Num()>16) {
   UE_LOG(LogTemp,Error,TEXT("U1 capture bounded refusal serial=%d extent=%dx%d pending=%d"),Serial,Size.X,Size.Y,Pending.Num()); return false;
  }
  LastSerialByKey.Add(V.GetViewKey(),Serial); CurrentSerial=Serial; ++Captures;
  UE_LOG(LogTemp,Display,TEXT("U1 CAPTURE serial=%d frame=%u key=%u cut=%d rect=%s"),Serial,V.Family->FrameNumber,V.GetViewKey(),int32(V.bCameraCut),*V.UnscaledViewRect.ToString());
  return true;
 }
 void Queue(FRDGBuilder& G,const FSceneView& V,FRDGTextureRef T,const TCHAR* Label) {
  FPending Q; Q.Label=Label; Q.Serial=CurrentSerial; Q.Frame=V.Family->FrameNumber; Q.Key=V.GetViewKey(); Q.Size=T->Desc.Extent; Q.Format=T->Desc.Format;
  Q.Readback=MakeUnique<FRHIGPUTextureReadback>(TEXT("U1.RawEvidence"));
  AddEnqueueCopyPass(G,Q.Readback.Get(),T,FResolveRect(0,0,Q.Size.X,Q.Size.Y)); Pending.Add(MoveTemp(Q));
 }
};
