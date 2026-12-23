#include <windows.h>
#include <wrl.h>
#include <ppltasks.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <emmintrin.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <icodecapi.h>
#include <codecapi.h>
#include <mutex>
#include <condition_variable>
#include <utility>
#include <thread>
#include <atomic>
#include <chrono>
#include <vector>
#include <deque>
#include <cstring>
#include <cwchar>
#include <memory>
#include <cstdio>
#include <string>
#include <cmath>
extern "C" void GX89Peer(const wchar_t*,const wchar_t*);
static void GizmoLog(const char* msg);
#include "gizmoxr_timing.h"
static void GizmoLog(const char* msg) { static std::mutex logMutex; std::lock_guard<std::mutex> lock(logMutex); try { std::wstring path(Windows::Storage::ApplicationData::Current->LocalFolder->Path->Data()); path += L"\\gizmoxr-stream.log"; FILE* f = nullptr; if (_wfopen_s(&f,path.c_str(),L"a")==0) { fprintf(f,"%s\n",msg); fclose(f); } } catch (...) {} }
namespace {
using Microsoft::WRL::ComPtr;

using Clock = std::chrono::steady_clock;
constexpr unsigned GXWidth=1920, GXHeight=1080, GXRate=60;
constexpr size_t GXRawLimit=1, GXEncodedLimit=16;
static std::atomic<bool> GXSharedRejected{false}; struct GXSharedSlot { ComPtr<ID3D11Texture2D> renderTex,videoTex; ComPtr<IDXGIKeyedMutex> producer,consumer; ComPtr<ID3D11VideoProcessorInputView> view; }; struct GXFrame { bool mono=false; unsigned long long trackingId=0; int64_t packStart=0, queued=0; std::vector<unsigned char> pixels; GXSharedSlot* shared=nullptr; bool gx53Wide=false; };
struct GXPacket { bool mono=false; unsigned long long trackingId=0; int64_t readyUs=0; LONGLONG pts=0; bool originalPts=false; std::vector<unsigned char> bytes; };
// GX87: one LAN headset at a time. Only a confirmed peer may update tracking.
static std::mutex gx87Mutex;
static std::wstring gx87Host, gx87Hello, gx87Active;
static Clock::time_point gx87Seen{};
static void GX87ClearPose();
static bool GX87Incoming(const wchar_t* host,const wchar_t* msg,unsigned n){
    std::lock_guard<std::mutex> guard(gx87Mutex);
    if(n==37 && std::wcsncmp(msg,L"GX87:",5)==0){
        unsigned a=0,b=0,c=0,d=0;
        if(swscanf_s(host,L"%u.%u.%u.%u",&a,&b,&c,&d)!=4 ||
           !(a==10 || (a==172 && b>=16 && b<=31) || (a==192 && b==168)))return false;
        if(gx87Active.empty() && std::wcsspn(msg+5,L"0123456789abcdef")==32){
            gx87Host=host;
            gx87Hello.assign(msg,n);
            gx87Seen=Clock::now();
        }
        return false;
    }
    return !gx87Active.empty() && gx87Active==host;
}
static bool GX87Take(std::wstring& host,std::wstring& hello){
    std::lock_guard<std::mutex> guard(gx87Mutex);
    if(gx87Host.empty() || Clock::now()-gx87Seen>std::chrono::seconds(3))return false;
    host=gx87Host;
    hello=gx87Hello;
    gx87Host.clear();
    return true;
}
static void GX87Select(const std::wstring& host){
    std::lock_guard<std::mutex> guard(gx87Mutex);
    gx87Host.clear();
    gx87Active=host;
    GX87ClearPose();
}
struct GXState {
    std::wstring host87,hello87;
    unsigned gx53Overlap=0, gx53Replaced=0, gx53Blocked=0, gx53WideCount=0; // render thread
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<GXFrame> raw;
    std::deque<GXPacket> encoded;
    std::atomic<bool> stop{false}, networkReady{false}, encoderReady{false}, encoderDone{false};
    std::atomic<bool> senderDone{false};
    unsigned captured=0, skipped=0, rawPeak=0; // render thread only
    Clock::time_point first{}, next{};
    GXSharedSlot shared[3]; bool sharedReady=false; unsigned sharedWrite=0;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11Texture2D> stages[3]; unsigned stageWrite=0, stageRead=0, stagePending=0, gpuBusy=0; // render thread only
    void Stop() { stop.store(true); cv.notify_all(); }
};
static void GXResult(const char* tag, HRESULT hr) {
    char msg[160]; sprintf_s(msg,sizeof(msg),"GizmoXR v39 %s: 0x%08X",tag,static_cast<unsigned>(hr)); GizmoLog(msg);
}
// GX41: the sender alone waits. A late completion owns only its signal,
// never a reference to a packet, socket owner, or replacement session.
struct GXIoSignal {
    std::mutex mutex;
    std::condition_variable cv;
    bool complete=false;
    void Finish() {
        { std::lock_guard<std::mutex> guard(mutex); complete=true; }
        cv.notify_one();
    }
    bool Wait(const std::atomic<bool>& stop, Clock::time_point deadline) {
        std::unique_lock<std::mutex> guard(mutex);
        while(!complete && !stop.load()) {
            const auto now=Clock::now();
            if(now>=deadline) return false;
            const auto poll=now+std::chrono::milliseconds(50);
            cv.wait_until(guard,poll<deadline?poll:deadline);
        }
        return complete && !stop.load();
    }
};

template<class Operation>
static auto GXIo(const std::shared_ptr<GXState>& state, Operation op,
                 Clock::time_point deadline, const char* timeoutMessage)
    -> decltype(concurrency::create_task(op).get()) {
    auto work=concurrency::create_task(op);
    if(!work.is_done()) {
        auto signal=std::make_shared<GXIoSignal>();
        using PendingTask=decltype(work);
        work.then([signal](PendingTask done) {
            // Observe failures even if cancellation completes after GXSend exits.
            try { done.get(); } catch(...) {}
            signal->Finish();
        }, concurrency::task_continuation_context::use_arbitrary());
        if(!signal->Wait(state->stop,deadline)) {
            const bool stopping=state->stop.load();
            state->Stop();
            try { op->Cancel(); } catch(...) {}
            GizmoLog(stopping ? "GX41 cancelling network I/O on stop" : timeoutMessage);
            throw ref new Platform::FailureException();
        }
    }
    return work.get();
}

static void GXSend(const std::shared_ptr<GXState>& state) {
    Windows::Networking::Sockets::StreamSocket^ socket=nullptr;
    Windows::Storage::Streams::DataWriter^ writer=nullptr;
    try {
        using namespace Windows::Networking;
        using namespace Windows::Networking::Sockets;
        using namespace Windows::Storage::Streams;
        socket=ref new StreamSocket();
        const auto connectBy=Clock::now()+std::chrono::seconds(5);
        GXIo(state,socket->ConnectAsync(ref new HostName(ref new Platform::String(state->host87.c_str())),L"9002"),
             connectBy,"GX41 connect timeout (5s)");
        if(state->stop.load()) throw ref new Platform::FailureException();
        writer=ref new DataWriter(socket->OutputStream);
        writer->ByteOrder=ByteOrder::LittleEndian;
        // Confirm this TCP connection belongs to the current discovery cycle.
        const auto by87=Clock::now()+std::chrono::seconds(3);
        writer->UnicodeEncoding=UnicodeEncoding::Utf8;
        writer->WriteString(ref new Platform::String(state->hello87.c_str()));
        if(GXIo(state,writer->StoreAsync(),by87,"GX87 hello timeout")!=37 ||
           !GXIo(state,writer->FlushAsync(),by87,"GX87 flush timeout"))
            throw ref new Platform::FailureException();
        auto reply87=ref new DataReader(socket->InputStream);
        if(GXIo(state,reply87->LoadAsync(1),by87,"GX87 response timeout")!=1 ||
           reply87->ReadByte()!=0x59)throw ref new Platform::FailureException();
        reply87->DetachStream();
        GX87Select(state->host87);
        GX89Peer(state->host87.c_str(),state->hello87.c_str());
        GizmoLog("GX87 headset confirmed");
        state->networkReady.store(true);
        GizmoLog("GX41 network ready");
        size_t total=0; double sendSum=0.0, sendMax=0.0;
        unsigned i=0; for(;!state->stop.load();++i) {
            GXPacket packet;
            {
                std::unique_lock<std::mutex> lock(state->mutex);
                if(!state->cv.wait_for(lock,std::chrono::seconds(12),[&](){return state->stop.load() || !state->encoded.empty() || state->encoderDone.load();}) || state->stop.load() || state->encoded.empty()) throw ref new Platform::FailureException();
                packet=std::move(state->encoded.front()); state->encoded.pop_front();
            }
            unsigned length=static_cast<unsigned>(packet.bytes.size());
            total+=length;
            if(!length || length>2097152) throw ref new Platform::FailureException();
            {
            // GX73: sample transitions and every 120th event. Never substitute a pose.
            static thread_local unsigned events73=0,zero73=0,mono73=0,previous73=99;
            const unsigned long long id73=packet.trackingId;
            const unsigned reason73=packet.originalPts?0u:4u;
            const unsigned kind73=(packet.mono)?2u:(id73?1u:0u);
            ++events73;
            if(kind73==2)++mono73;
            if(kind73==0)++zero73;
            if(kind73!=previous73 || events73%120==0 || (kind73==0 && zero73%30==1)){
                char line73[224];
                sprintf_s(line73,sizeof(line73),"GX73 wire n=%u state=%s id=%llu zero=%u mono=%u reason=%u",
                          events73,kind73==2?"mono":(kind73?"valid":"zero"),id73,zero73,mono73,reason73);
                GizmoLog(line73);
            }
            previous73=kind73;
            }
            constexpr bool gx55Extended=true; writer->WriteUInt32(length | (packet.mono ? 0x80000000u : 0u) | (gx55Extended ? 0x40000000u : 0u)); writer->WriteUInt32(i); writer->WriteInt64(packet.pts); if(gx55Extended) writer->WriteUInt64(packet.trackingId);
            writer->WriteBytes(Platform::ArrayReference<unsigned char>(packet.bytes.data(),length));
            static thread_local GX42::Metric encodedWait;
            encodedWait.record("encoded_wait",GX42::nowUs()-packet.readyUs);
            auto sendStart=Clock::now();
            const auto sendBy=sendStart+std::chrono::seconds(3);
            if(GXIo(state,writer->StoreAsync(),sendBy,"GX41 store timeout (3s)")!=length+(gx55Extended?24u:16u) ||
               state->stop.load() ||
               !GXIo(state,writer->FlushAsync(),sendBy,"GX41 flush timeout (3s total)"))
                throw ref new Platform::FailureException();
            double sendMs=std::chrono::duration<double,std::milli>(Clock::now()-sendStart).count(); sendSum+=sendMs; if(sendMs>sendMax) sendMax=sendMs; if((i+1)%120==0){ char timing[200]; sprintf_s(timing,sizeof(timing),"GX network timing avg=%.3f ms max=%.3f ms",sendSum/120.0,sendMax); GizmoLog(timing); sendSum=0.0; sendMax=0.0; }
        }
        writer->DetachStream();

        char msg[160]; sprintf_s(msg,sizeof(msg),"GizmoXR v39 sent %u frames, %zu bytes",i,total); GizmoLog(msg);
    } catch(Platform::Exception^ e) { GXResult("GX41 network ended",e->HResult); state->Stop(); }
      catch(...) { GizmoLog("GizmoXR v39 network failed"); state->Stop(); }
    state->Stop();
    GX89Peer(nullptr,nullptr);
    GX87Select(L"");
    state->networkReady.store(false);
    try { if(socket!=nullptr) delete socket; } catch(...) {}
    try { if(writer!=nullptr) delete writer; } catch(...) {}
    state->senderDone.store(true);
    GizmoLog("GX41 sender exited");
}
struct GXGPU { ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> ctx; ComPtr<ID3D11VideoDevice> vd; ComPtr<ID3D11VideoContext> vc; ComPtr<ID3D11VideoProcessorEnumerator> en; ComPtr<ID3D11VideoProcessor> vp; ComPtr<ID3D11Texture2D> src; ComPtr<ID3D11VideoProcessorInputView> iv; bool ready=false; HRESULT MakeBuffer(const GXFrame& frame,IMFMediaBuffer** buffer){ if(!ready || (!frame.shared && frame.pixels.size()!=GXWidth*GXHeight*4)) return E_FAIL; D3D11_TEXTURE2D_DESC d{}; d.Width=GXWidth; d.Height=GXHeight; d.MipLevels=d.ArraySize=1; d.SampleDesc.Count=1; d.Usage=D3D11_USAGE_DEFAULT; d.BindFlags=D3D11_BIND_RENDER_TARGET; d.Format=DXGI_FORMAT_NV12; ComPtr<ID3D11Texture2D> dst; HRESULT h=device->CreateTexture2D(&d,nullptr,dst.GetAddressOf()); if(FAILED(h)) return h; D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{}; ovd.ViewDimension=D3D11_VPOV_DIMENSION_TEXTURE2D; ComPtr<ID3D11VideoProcessorOutputView> ov; h=vd->CreateVideoProcessorOutputView(dst.Get(),en.Get(),&ovd,ov.GetAddressOf()); if(FAILED(h)) return h; if(frame.shared){ h=frame.shared->consumer->AcquireSync(1,100); if(h!=S_OK) return E_FAIL; } else ctx->UpdateSubresource(src.Get(),0,nullptr,frame.pixels.data(),GXWidth*4,0); D3D11_VIDEO_PROCESSOR_STREAM stream{}; stream.Enable=TRUE; stream.pInputSurface=frame.shared?frame.shared->view.Get():iv.Get(); h=vc->VideoProcessorBlt(vp.Get(),ov.Get(),0,1,&stream); if(frame.shared){ ctx->Flush(); HRESULT release=frame.shared->consumer->ReleaseSync(0); if(FAILED(release)) return release; } if(FAILED(h)) return h; return MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D),dst.Get(),0,FALSE,buffer); } };
static HRESULT GXInputCPU(IMFTransform* transform,DWORD id,const GXFrame& frame,unsigned index,bool bt709) {
    if(frame.pixels.size()!=GXWidth*GXHeight*4) return E_FAIL;
    ComPtr<IMFMediaBuffer> buffer; ComPtr<IMFSample> sample;
    const DWORD size=GXWidth*GXHeight*3/2;
    HRESULT q=MFCreateMemoryBuffer(size,buffer.GetAddressOf()); if(FAILED(q)) return q;
    auto convertStart=Clock::now(); BYTE* data=nullptr; if(FAILED(q=buffer->Lock(&data,nullptr,nullptr))) return q;
    static_assert(GXWidth%4==0 && GXHeight%2==0,"SIMD dimensions");
    const auto mask=_mm_set1_epi32(255), ones=_mm_set1_epi16(1);
    auto mul=[](__m128i v,int c){return _mm_mullo_epi16(v,_mm_set1_epi16(static_cast<short>(c)));};
    auto avg=[&](__m128i v){auto t=_mm_madd_epi16(v,ones); t=_mm_srli_epi32(_mm_add_epi32(t,_mm_shuffle_epi32(t,_MM_SHUFFLE(1,0,3,2))),2); return _mm_packs_epi32(t,t);};
    for(unsigned y=0;y<GXHeight;y+=2) for(unsigned x=0;x<GXWidth;x+=4) {
        const auto p0=frame.pixels.data()+(y*GXWidth+x)*4;
        const auto p1=p0+GXWidth*4;
        const auto a=_mm_loadu_si128(reinterpret_cast<const __m128i*>(p0)), b=_mm_loadu_si128(reinterpret_cast<const __m128i*>(p1));
        const auto B=_mm_packs_epi32(_mm_and_si128(a,mask),_mm_and_si128(b,mask));
        const auto G=_mm_packs_epi32(_mm_and_si128(_mm_srli_epi32(a,8),mask),_mm_and_si128(_mm_srli_epi32(b,8),mask));
        const auto R=_mm_packs_epi32(_mm_and_si128(_mm_srli_epi32(a,16),mask),_mm_and_si128(_mm_srli_epi32(b,16),mask));
        auto Y=_mm_add_epi16(_mm_add_epi16(mul(R,bt709?47:66),mul(G,bt709?157:129)),_mm_add_epi16(mul(B,bt709?16:25),_mm_set1_epi16(128)));
        Y=_mm_add_epi16(_mm_srli_epi16(Y,8),_mm_set1_epi16(16));
        auto packedY=_mm_packus_epi16(Y,Y);
        int lo=_mm_cvtsi128_si32(packedY), hi=_mm_cvtsi128_si32(_mm_srli_si128(packedY,4));
        std::memcpy(data+y*GXWidth+x,&lo,4); std::memcpy(data+(y+1)*GXWidth+x,&hi,4);
        auto r=avg(R),g=avg(G),bl=avg(B);
        auto u=_mm_add_epi16(_mm_add_epi16(mul(r,bt709?-26:-38),mul(g,bt709?-86:-74)),_mm_add_epi16(mul(bl,112),_mm_set1_epi16(128)));
        auto v=_mm_add_epi16(_mm_add_epi16(mul(r,112),mul(g,bt709?-102:-94)),_mm_add_epi16(mul(bl,bt709?-10:-18),_mm_set1_epi16(128)));
        u=_mm_add_epi16(_mm_srai_epi16(u,8),_mm_set1_epi16(128));
        v=_mm_add_epi16(_mm_srai_epi16(v,8),_mm_set1_epi16(128));
        auto z=_mm_unpacklo_epi16(u,v); int chroma=_mm_cvtsi128_si32(_mm_packus_epi16(z,z));
        std::memcpy(data+GXWidth*GXHeight+(y/2)*GXWidth+x,&chroma,4);
    }
    buffer->Unlock();
    if(FAILED(q=buffer->SetCurrentLength(size))) return q;
    if(FAILED(q=MFCreateSample(sample.GetAddressOf()))) return q;
    if(FAILED(q=sample->AddBuffer(buffer.Get()))) return q;
    if(FAILED(q=sample->SetSampleTime(static_cast<LONGLONG>(index)*10000000/GXRate))) return q;
    if(FAILED(q=sample->SetSampleDuration(static_cast<LONGLONG>(index+1)*10000000/GXRate-static_cast<LONGLONG>(index)*10000000/GXRate))) return q;
    auto inputStart=Clock::now(); HRESULT result=transform->ProcessInput(id,sample.Get(),0); auto inputEnd=Clock::now(); static long long prepUs=0,inputUs=0; static unsigned measured=0; prepUs+=std::chrono::duration_cast<std::chrono::microseconds>(inputStart-convertStart).count(); inputUs+=std::chrono::duration_cast<std::chrono::microseconds>(inputEnd-inputStart).count(); ++measured; if(measured%30==0){ char report[200]; sprintf_s(report,sizeof(report),"GizmoXR profiler: frames=%u avgPrepUs=%lld avgInputUs=%lld",measured,prepUs/measured,inputUs/measured); GizmoLog(report); } return result;
}
static bool GXGPURejected=false; static HRESULT GXInput(GXGPU& gpu,IMFTransform* transform,DWORD id,const GXFrame& frame,unsigned index){ if(!gpu.ready || GXGPURejected) return GXInputCPU(transform,id,frame,index,gpu.ready); auto start=Clock::now(); ComPtr<IMFMediaBuffer> buffer; ComPtr<IMFSample> sample; HRESULT q=gpu.MakeBuffer(frame,buffer.GetAddressOf()); if(SUCCEEDED(q)) q=buffer->SetCurrentLength(GXWidth*GXHeight*3/2); if(SUCCEEDED(q)) q=MFCreateSample(sample.GetAddressOf()); if(SUCCEEDED(q)) q=sample->AddBuffer(buffer.Get()); if(SUCCEEDED(q)) q=sample->SetSampleTime(static_cast<LONGLONG>(index)*10000000/GXRate); if(SUCCEEDED(q)) q=sample->SetSampleDuration(static_cast<LONGLONG>(index+1)*10000000/GXRate-static_cast<LONGLONG>(index)*10000000/GXRate); if(FAILED(q)){ if(frame.shared) return q; GXResult("GPU preparation fallback",q); GXGPURejected=true; return GXInputCPU(transform,id,frame,index,true); } auto input=Clock::now(); q=transform->ProcessInput(id,sample.Get(),0); auto end=Clock::now(); if(FAILED(q)){ GXResult("GPU encoder submission",q); if(q!=MF_E_NOTACCEPTING) GXGPURejected=true; return q; } static unsigned count=0; static long long prep=0,enc=0; prep+=std::chrono::duration_cast<std::chrono::microseconds>(input-start).count(); enc+=std::chrono::duration_cast<std::chrono::microseconds>(end-input).count(); if(++count==1 || count%30==0){ char msg[200]; sprintf_s(msg,sizeof(msg),"GX live GPU profiler frames=%u avgPrepUs=%lld avgInputUs=%lld",count,prep/count,enc/count); GizmoLog(msg); } return q; }
static HRESULT GXOutput(IMFTransform* transform,DWORD id,GXPacket& packet,unsigned index) {
    MFT_OUTPUT_STREAM_INFO info{}; HRESULT q=transform->GetOutputStreamInfo(id,&info); if(FAILED(q)) return q;
    ComPtr<IMFSample> allocated;
    if(!(info.dwFlags&(MFT_OUTPUT_STREAM_PROVIDES_SAMPLES|MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
        ComPtr<IMFMediaBuffer> buffer;
        if(FAILED(q=MFCreateAlignedMemoryBuffer(info.cbSize,info.cbAlignment>1?info.cbAlignment-1:0,buffer.GetAddressOf()))) return q;
        if(FAILED(q=MFCreateSample(allocated.GetAddressOf()))) return q;
        if(FAILED(q=allocated->AddBuffer(buffer.Get()))) return q;
    }
    MFT_OUTPUT_DATA_BUFFER output{}; output.dwStreamID=id; output.pSample=allocated.Get(); DWORD flags=0;
    q=transform->ProcessOutput(0,1,&output,&flags);
    ComPtr<IMFSample> result;
    if(output.pSample==allocated.Get()) result=allocated; else result.Attach(output.pSample);
    if(output.pEvents) output.pEvents->Release();
    if(FAILED(q)) return q;
    if(!result.Get()) return E_FAIL;
    ComPtr<IMFMediaBuffer> packed; if(FAILED(q=result->ConvertToContiguousBuffer(packed.GetAddressOf()))) return q;
    BYTE* raw=nullptr; DWORD length=0; if(FAILED(q=packed->Lock(&raw,nullptr,&length))) return q;
    if(!length || length>2097152) { packed->Unlock(); return E_FAIL; }
    try { packet.bytes.assign(raw,raw+length); } catch(...) { packed->Unlock(); throw; }
    packed->Unlock();
    packet.originalPts=SUCCEEDED(result->GetSampleTime(&packet.pts)); if(!packet.originalPts) packet.pts=static_cast<LONGLONG>(index)*10000000/GXRate;
    return S_OK;
}
static HRESULT GXRunMFT(const std::shared_ptr<GXState>& state,IMFTransform* transform) {
    ComPtr<IMFAttributes> attrs; HRESULT r=transform->GetAttributes(attrs.GetAddressOf()); if(FAILED(r)) return r;
    UINT32 asyncMode=0; attrs->GetUINT32(MF_TRANSFORM_ASYNC,&asyncMode); if(!asyncMode) return E_FAIL;
    if(FAILED(r=attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK,TRUE))) return r;
    GXGPU gpu;
    ComPtr<IMFDXGIDeviceManager> manager; UINT32 aware=0,token=0; attrs->GetUINT32(MF_SA_D3D11_AWARE,&aware);
    if(aware) {
        if(FAILED(r=MFCreateDXGIDeviceManager(&token,manager.GetAddressOf()))) return r;
        ComPtr<ID3D11Device> videoDevice; ComPtr<ID3D11DeviceContext> videoContext; r=D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_VIDEO_SUPPORT|D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,videoDevice.GetAddressOf(),nullptr,videoContext.GetAddressOf()); GXResult("dedicated video device",r); if(FAILED(r)) return r; ComPtr<ID3D11Multithread> videoMT; if(FAILED(r=videoContext.As(&videoMT))) return r; videoMT->SetMultithreadProtected(TRUE); if(FAILED(r=manager->ResetDevice(videoDevice.Get(),token))) return r;
        {
            ComPtr<ID3D11VideoDevice> vd; HRESULT h=videoDevice.As(&vd); GXResult("GPU probe video device",h);
            if(SUCCEEDED(h)) {
                D3D11_VIDEO_PROCESSOR_CONTENT_DESC d{};
                d.InputFrameFormat=D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
                d.InputFrameRate.Numerator=GXRate; d.InputFrameRate.Denominator=1; d.OutputFrameRate=d.InputFrameRate;
                d.InputWidth=d.OutputWidth=GXWidth; d.InputHeight=d.OutputHeight=GXHeight;
                d.Usage=D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
                ComPtr<ID3D11VideoProcessorEnumerator> en; h=vd->CreateVideoProcessorEnumerator(&d,en.GetAddressOf()); GXResult("GPU probe enumerator",h);
                if(SUCCEEDED(h)) {
                    UINT bgra=0,nv12=0;
                    GXResult("GPU probe BGRA",en->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM,&bgra));
                    GXResult("GPU probe NV12",en->CheckVideoProcessorFormat(DXGI_FORMAT_NV12,&nv12));
                    char msg[160]; sprintf_s(msg,sizeof(msg),"GX GPU probe BGRA=%u NV12=%u conversionCandidate=%u",bgra,nv12,((bgra&1)&&(nv12&2))?1u:0u); GizmoLog(msg);
                    if((bgra&1)&&(nv12&2)) {
                        auto test=[&]()->HRESULT {
                            ComPtr<ID3D11VideoContext> vc; HRESULT q=videoContext.As(&vc); if(FAILED(q)) return q;
                            ComPtr<ID3D11VideoProcessor> vp; q=vd->CreateVideoProcessor(en.Get(),0,vp.GetAddressOf()); GXResult("GPU processor creation",q); if(FAILED(q)) return q;
                            D3D11_TEXTURE2D_DESC td{}; td.Width=GXWidth; td.Height=GXHeight; td.MipLevels=td.ArraySize=1; td.SampleDesc.Count=1; td.Usage=D3D11_USAGE_DEFAULT; td.BindFlags=D3D11_BIND_RENDER_TARGET; td.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
                            std::vector<unsigned> red(GXWidth*GXHeight,0xFFFF0000u); D3D11_SUBRESOURCE_DATA init{}; init.pSysMem=red.data(); init.SysMemPitch=GXWidth*4;
                            ComPtr<ID3D11Texture2D> src,dst,readback; q=videoDevice->CreateTexture2D(&td,&init,src.GetAddressOf()); GXResult("GPU BGRA texture",q); if(FAILED(q)) return q;
                            td.Format=DXGI_FORMAT_NV12; q=videoDevice->CreateTexture2D(&td,nullptr,dst.GetAddressOf()); GXResult("GPU NV12 texture",q); if(FAILED(q)) return q;
                            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{}; ivd.ViewDimension=D3D11_VPIV_DIMENSION_TEXTURE2D;
                            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{}; ovd.ViewDimension=D3D11_VPOV_DIMENSION_TEXTURE2D;
                            ComPtr<ID3D11VideoProcessorInputView> iv; ComPtr<ID3D11VideoProcessorOutputView> ov;
                            q=vd->CreateVideoProcessorInputView(src.Get(),en.Get(),&ivd,iv.GetAddressOf()); GXResult("GPU input view",q); if(FAILED(q)) return q;
                            q=vd->CreateVideoProcessorOutputView(dst.Get(),en.Get(),&ovd,ov.GetAddressOf()); GXResult("GPU output view",q); if(FAILED(q)) return q;
                            RECT rect{0,0,GXWidth,GXHeight}; vc->VideoProcessorSetStreamSourceRect(vp.Get(),0,TRUE,&rect); vc->VideoProcessorSetStreamDestRect(vp.Get(),0,TRUE,&rect); vc->VideoProcessorSetOutputTargetRect(vp.Get(),TRUE,&rect);
                            vc->VideoProcessorSetStreamFrameFormat(vp.Get(),0,D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE); vc->VideoProcessorSetStreamAutoProcessingMode(vp.Get(),0,FALSE);
                            D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs{}; vc->VideoProcessorSetStreamColorSpace(vp.Get(),0,&cs); cs.Nominal_Range=D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235; vc->VideoProcessorSetOutputColorSpace(vp.Get(),&cs);
                            ComPtr<ID3D11VideoContext1> vc1; HRESULT csHr=vc.As(&vc1); GXResult("GPU explicit colour space",csHr); if(SUCCEEDED(csHr)){ vc1->VideoProcessorSetStreamColorSpace1(vp.Get(),0,DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709); vc1->VideoProcessorSetOutputColorSpace1(vp.Get(),DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709); }
                            D3D11_VIDEO_PROCESSOR_STREAM stream{}; stream.Enable=TRUE; stream.pInputSurface=iv.Get();
                            q=vc->VideoProcessorBlt(vp.Get(),ov.Get(),0,1,&stream); GXResult("GPU actual conversion",q); if(FAILED(q)) return q;
                            td.Usage=D3D11_USAGE_STAGING; td.BindFlags=0; td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
                            q=videoDevice->CreateTexture2D(&td,nullptr,readback.GetAddressOf()); if(FAILED(q)) return q;
                            videoContext->CopyResource(readback.Get(),dst.Get()); D3D11_MAPPED_SUBRESOURCE m{}; q=videoContext->Map(readback.Get(),0,D3D11_MAP_READ,0,&m); if(FAILED(q)) return q;
                            const auto pixels=static_cast<const BYTE*>(m.pData); unsigned y=pixels[0],u=pixels[m.RowPitch*GXHeight],v=pixels[m.RowPitch*GXHeight+1]; videoContext->Unmap(readback.Get(),0);
                            char report[160]; sprintf_s(report,sizeof(report),"GX GPU red test Y=%u U=%u V=%u",y,u,v); GizmoLog(report); if(y>=61 && y<=65 && u>=100 && u<=104 && v>=238 && v<=242){ gpu.device=videoDevice; gpu.ctx=videoContext; gpu.vd=vd; gpu.vc=vc; gpu.en=en; gpu.vp=vp; gpu.src=src; gpu.iv=iv; gpu.ready=true; GizmoLog("GX live GPU converter ready"); } return S_OK;
                        }; GXResult("GPU conversion test result",test());
                    }
                }
            }
        }
        if(FAILED(r=transform->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,reinterpret_cast<ULONG_PTR>(manager.Get())))) return r;
    }
    DWORD inputs=0,outputs=0,inID=0,outID=0;
    if(FAILED(r=transform->GetStreamCount(&inputs,&outputs))) return r;
    if(inputs!=1 || outputs!=1) return E_FAIL;
    r=transform->GetStreamIDs(1,&inID,1,&outID); if(r==E_NOTIMPL){inID=0;outID=0;} else if(FAILED(r)) return r;
    ComPtr<IMFMediaType> outType,inType;
    auto makeType=[&gpu](IMFMediaType** type,REFGUID subtype)->HRESULT {
        HRESULT x=MFCreateMediaType(type); if(FAILED(x)) return x;
        if(FAILED(x=(*type)->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video))) return x;
        if(FAILED(x=(*type)->SetGUID(MF_MT_SUBTYPE,subtype))) return x;
        if(FAILED(x=MFSetAttributeSize(*type,MF_MT_FRAME_SIZE,GXWidth,GXHeight))) return x;
        if(FAILED(x=MFSetAttributeRatio(*type,MF_MT_FRAME_RATE,GXRate,1))) return x;
        if(FAILED(x=MFSetAttributeRatio(*type,MF_MT_PIXEL_ASPECT_RATIO,1,1))) return x;
        if(FAILED(x=(*type)->SetUINT32(MF_MT_YUV_MATRIX,gpu.ready?MFVideoTransferMatrix_BT709:MFVideoTransferMatrix_BT601))) return x; if(FAILED(x=(*type)->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE,MFNominalRange_16_235))) return x; return (*type)->SetUINT32(MF_MT_INTERLACE_MODE,MFVideoInterlace_Progressive);
    };
    if(FAILED(r=makeType(outType.GetAddressOf(),MFVideoFormat_H264))) return r;
    if(FAILED(r=outType->SetUINT32(MF_MT_AVG_BITRATE,40000000))) return r;
    if(FAILED(r=outType->SetUINT32(MF_MT_MPEG2_PROFILE,77))) return r;
    // GX66: preserve the initial low-latency request, then inspect the negotiated encoder.
    ComPtr<ICodecAPI> codec;
    HRESULT low=transform->QueryInterface(IID_PPV_ARGS(codec.GetAddressOf()));
    GXResult("GX66 ICodecAPI",low);
    auto gx66Request=[&](){
        VARIANT v{};
        v.vt=VT_BOOL;
        v.boolVal=VARIANT_TRUE;
        return codec->SetValue(&CODECAPI_AVLowLatencyMode,&v);
    };
    if(codec.Get()){
        low=gx66Request();
        GXResult("GX66 low SetValue before types",low);
    }
    if(FAILED(r=transform->SetOutputType(outID,outType.Get(),0))) return r;
    if(FAILED(r=makeType(inType.GetAddressOf(),MFVideoFormat_NV12))) return r;
    if(FAILED(r=transform->SetInputType(inID,inType.Get(),0))) return r;
    if(codec.Get()){
        const HRESULT support66=codec->IsSupported(&CODECAPI_AVLowLatencyMode);
        const HRESULT writable66=codec->IsModifiable(&CODECAPI_AVLowLatencyMode);
        GXResult("GX66 low supported after types",support66);
        GXResult("GX66 low modifiable after types",writable66);
        if(FAILED(low) && support66==S_OK && writable66==S_OK){
            GXResult("GX66 low SetValue retry after types",gx66Request());
        }
        auto gx66Read=[&](const GUID* key,const char* label){
            VARIANT v{};
            const HRESULT hr=codec->GetValue(key,&v);
            GXResult(label,hr);
            if(hr==S_OK){
                char msg[160];
                if(v.vt==VT_BOOL)
                    sprintf_s(msg,sizeof(msg),"%s BOOL=%d",label,v.boolVal!=VARIANT_FALSE?1:0);
                else if(v.vt==VT_UI4)
                    sprintf_s(msg,sizeof(msg),"%s UI4=%lu",label,(unsigned long)v.ulVal);
                else
                    sprintf_s(msg,sizeof(msg),"%s unexpected type=%u",label,(unsigned)v.vt);
                GizmoLog(msg);
            }
            VariantClear(&v);
        };
        gx66Read(&CODECAPI_AVLowLatencyMode,"GX66 low readback");
        gx66Read(&CODECAPI_AVEncMPVDefaultBPictureCount,"GX66 B count readback");
    }
    ComPtr<IMFMediaEventGenerator> events; if(FAILED(r=transform->QueryInterface(IID_PPV_ARGS(events.GetAddressOf())))) return r;
    if(FAILED(r=transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING,0))) return r;
    // Ensure streaming is stopped even if a queue or encoder fails.
    struct EndStreaming { IMFTransform* t; ~EndStreaming(){ t->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH,0); t->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING,0); } } end{transform};
    if(FAILED(r=transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0))) return r;
    state->encoderReady.store(true); GizmoLog("GizmoXR v39 encoder ready");
    auto deadline=Clock::now()+std::chrono::seconds(15);
    struct PendingTiming { LONGLONG pts; int64_t startUs; bool mono; unsigned long long trackingId; };
    GX42::Metric encodeTime, packTime, rawWait, captureInterval, inputInterval;
    std::deque<PendingTiming> gxPendingPts; unsigned gxMatched=0,gxMissing=0,gxFallback=0,gxExpired=0; unsigned submitted=0,received=0,credits=0,encodedPeak=0; size_t bytes=0; bool drained=false;
    while(!drained && !state->stop.load() && Clock::now()<deadline) {
        // Retain input credits when capture has not yet produced a frame.
        ComPtr<IMFMediaEvent> event;
        r=events->GetEvent(MF_EVENT_FLAG_NO_WAIT,event.GetAddressOf());
        if(r!=MF_E_NO_EVENTS_AVAILABLE) {
            if(FAILED(r)) return r;
            HRESULT status=S_OK; if(FAILED(r=event->GetStatus(&status))) return r; if(FAILED(status)) return status;
            MediaEventType type; if(FAILED(r=event->GetType(&type))) return r;
            if(type==METransformNeedInput) { ++credits; }
            else if(type==METransformHaveOutput) {
                GXPacket packet; if(FAILED(r=GXOutput(transform,outID,packet,received))) return r;
                if(!packet.originalPts){++gxFallback;}else{auto it=gxPendingPts.begin(); while(it!=gxPendingPts.end() && it->pts!=packet.pts)++it; if(it!=gxPendingPts.end()){++gxMatched; packet.mono=it->mono; packet.trackingId=it->trackingId; encodeTime.record("encode",GX42::nowUs()-it->startUs); gxPendingPts.erase(it);}else{++gxMissing;}} if((received+1)%120==0){char diag[256];sprintf_s(diag,sizeof(diag),"GX POSE SYNC matched=%u missing=%u fallback=%u expired=%u pending=%u",gxMatched,gxMissing,gxFallback,gxExpired,static_cast<unsigned>(gxPendingPts.size()));GizmoLog(diag);} bytes+=packet.bytes.size(); deadline=Clock::now()+std::chrono::seconds(15);
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if(state->encoded.size()>=GXEncodedLimit) { GizmoLog("GizmoXR v39 encoded queue full"); return E_FAIL; }
                    packet.readyUs=GX42::nowUs();
                    state->encoded.push_back(std::move(packet));
                    if(state->encoded.size()>encodedPeak) encodedPeak=static_cast<unsigned>(state->encoded.size());
                }
                ++received; state->cv.notify_all();
            } else if(type==METransformDrainComplete) drained=true;
        }
        bool fed=false;
        if(credits) {
            GXFrame frame;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if(!state->raw.empty()) { frame=std::move(state->raw.front()); state->raw.pop_front(); }
            }
            if(frame.shared || !frame.pixels.empty()) {
                const auto startUs=GX42::nowUs();
                if(frame.queued) {
                    captureInterval.tick("pack_interval",frame.packStart);
                    inputInterval.tick("gx53_input_interval",startUs);
                    packTime.record("pack",frame.queued-frame.packStart);
                    rawWait.record("raw_wait",startUs-frame.queued);
                }
                {
                // GX73: sample transitions and every 120th event. Never substitute a pose.
                static thread_local unsigned events73=0,zero73=0,mono73=0,previous73=99;
                const unsigned long long id73=frame.trackingId;
                const unsigned reason73=0u;
                const unsigned kind73=(frame.mono)?2u:(id73?1u:0u);
                ++events73;
                if(kind73==2)++mono73;
                if(kind73==0)++zero73;
                if(kind73!=previous73 || events73%120==0 || (kind73==0 && zero73%30==1)){
                    char line73[224];
                    sprintf_s(line73,sizeof(line73),"GX73 input n=%u state=%s id=%llu zero=%u mono=%u reason=%u",
                              events73,kind73==2?"mono":(kind73?"valid":"zero"),id73,zero73,mono73,reason73);
                    GizmoLog(line73);
                }
                previous73=kind73;
                }
                if(FAILED(r=GXInput(gpu,transform,inID,frame,submitted))){ if(frame.shared){ GXSharedRejected.store(true); GXResult("Shared frame failed; reverting on restart",r); } return r; }
                gxPendingPts.push_back({static_cast<LONGLONG>(submitted)*10000000/GXRate,startUs,frame.mono,frame.trackingId}); if(gxPendingPts.size()>128){gxPendingPts.pop_front(); ++gxExpired;} --credits; ++submitted; fed=true;

            }
        }
        if(!event.Get() && !fed) std::this_thread::yield();
    }
    char report[200]; sprintf_s(report,sizeof(report),"GizmoXR v39 encode submitted=%u received=%u bytes=%zu drained=%u encodedPeak=%u",submitted,received,bytes,drained?1u:0u,encodedPeak); GizmoLog(report);
    return state->stop.load()?S_OK:E_FAIL;
}
static void GXEncode(const std::shared_ptr<GXState>& state) { auto connectDeadline=Clock::now()+std::chrono::seconds(60); GizmoLog("GX encoder waiting for network"); while(!state->networkReady.load() && !state->stop.load() && Clock::now()<connectDeadline) std::this_thread::sleep_for(std::chrono::milliseconds(20)); if(state->stop.load() || !state->networkReady.load()) { GizmoLog("GX encoder network wait aborted"); state->Stop(); state->encoderDone.store(true); return; } GizmoLog("GX encoder starting after TCP connection");
    HRESULT result=E_FAIL;
    HRESULT start=MFStartup(MF_VERSION);
    if(SUCCEEDED(start)) {
        IMFActivate** encoders=nullptr; UINT32 count=0;
        MFT_REGISTER_TYPE_INFO output={MFMediaType_Video,MFVideoFormat_H264};
        result=MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,MFT_ENUM_FLAG_HARDWARE|MFT_ENUM_FLAG_SORTANDFILTER,nullptr,&output,&encoders,&count);
        if(SUCCEEDED(result)) {
            result=E_FAIL;
            if(count && encoders) {
                ComPtr<IMFTransform> transform;
                result=encoders[0]->ActivateObject(IID_PPV_ARGS(transform.GetAddressOf()));
                if(SUCCEEDED(result)) {
                    try { result=GXRunMFT(state,transform.Get()); }
                    catch(Platform::Exception^ e) { result=e->HResult; }
                    catch(...) { result=E_FAIL; }
                    transform.Reset(); encoders[0]->ShutdownObject();
                }
            }
        }
        if(encoders) { for(UINT32 i=0;i<count;++i) encoders[i]->Release(); CoTaskMemFree(encoders); }
        MFShutdown();
    } else result=start;
    GXResult("encoder result",result);
    if(FAILED(result)) state->Stop();
    state->encoderDone.store(true); state->cv.notify_all();
}

}

static std::shared_ptr<GXState> stkStream;
static Clock::time_point stkRetry{};
static std::mutex stkPoseMutex;
static float stkPose[6]{};
static Clock::time_point stkPoseTime{};
static unsigned long long stkTrackingId=0;
static bool stkCenterValid=false, stkRecenterHeld=false; static float stkCenterYaw=0.0f, stkCenterPitch=0.0f, stkCenterRoll=0.0f, stkCenterPos[3]{}; static float STKWrapYaw(float yaw){ while(yaw>180.0f) yaw-=360.0f; while(yaw<-180.0f) yaw+=360.0f; return yaw; } static bool STKRecenterPressed(){ try { auto pads=Windows::Gaming::Input::Gamepad::Gamepads; if(!pads || pads->Size==0) return false; auto reading=pads->GetAt(0)->GetCurrentReading(); auto mask=Windows::Gaming::Input::GamepadButtons::LeftThumbstick | Windows::Gaming::Input::GamepadButtons::RightThumbstick; return (reading.Buttons & mask)==mask; } catch(...) { return false; } }
namespace {
static void GX87ClearPose(){
    std::lock_guard<std::mutex> guard(stkPoseMutex);
    stkPoseTime=Clock::time_point{};
    stkTrackingId=0;
    stkCenterValid=false;
    stkRecenterHeld=false;
}
}
static void STKSetPose(float yaw,float pitch,float roll,float x,float y,float z,unsigned long long trackingId=0){ std::lock_guard<std::mutex> lock(stkPoseMutex); float p[]={yaw,pitch,roll,x,y,z}; std::memcpy(stkPose,p,sizeof(p)); stkTrackingId=trackingId; stkPoseTime=Clock::now(); }
// Render-thread measurements only. Never log under the pose mutex.
static thread_local int64_t cameraAgeUs=-1;
static thread_local unsigned long long gxCameraTrackingId=0;
// GX73 camera reason: 1 reset, 2 stale, 3 pose without ID, 0 valid, 5 never set.
static thread_local unsigned gx73Reason=5;
extern "C" unsigned long long GX55CameraTrackingId(){
    {
    // GX73: sample transitions and every 120th event. Never substitute a pose.
    static thread_local unsigned events73=0,zero73=0,mono73=0,previous73=99;
    const unsigned long long id73=gxCameraTrackingId;
    const unsigned reason73=gx73Reason;
    const unsigned kind73=(false)?2u:(id73?1u:0u);
    ++events73;
    if(kind73==2)++mono73;
    if(kind73==0)++zero73;
    if(kind73!=previous73 || events73%120==0 || (kind73==0 && zero73%30==1)){
        char line73[224];
        sprintf_s(line73,sizeof(line73),"GX73 camera n=%u state=%s id=%llu zero=%u mono=%u reason=%u",
                  events73,kind73==2?"mono":(kind73?"valid":"zero"),id73,zero73,mono73,reason73);
        GizmoLog(line73);
    }
    previous73=kind73;
    }
    return gxCameraTrackingId;
}
extern "C" void GX55ResetCameraTrackingId(){ gxCameraTrackingId=0; gx73Reason=1; }
extern "C" void GX80CameraState(int mode,bool animation,bool normal){ static thread_local int previous=-999; static thread_local bool prevAnim=false; if(!normal || animation) gx73Reason=animation?6u:7u; if(mode!=previous || animation!=prevAnim){char msg[160]; sprintf_s(msg,sizeof(msg),"GX80 camera mode=%d animation=%u normal=%u",mode,unsigned(animation),unsigned(normal)); GizmoLog(msg); previous=mode; prevAnim=animation;} }
extern "C" long long GX42BeginReadback() {
    static thread_local GX42::Metric poseAge;
    if(cameraAgeUs>=0) poseAge.record("pose_rx_to_camera",cameraAgeUs);
    cameraAgeUs=-1;
    return GX42::nowUs();
}
extern "C" void GX42EndReadback(long long start) {
    static thread_local GX42::Metric readback;
    if(start) readback.record("stereo_readback",GX42::nowUs()-start);
}
extern "C" bool GizmoXRGetCameraPose(float* p,float* center){ const bool pressed=STKRecenterPressed(); std::lock_guard<std::mutex> lock(stkPoseMutex); if(center){gxCameraTrackingId=0;gx73Reason=2;} if(Clock::now()-stkPoseTime>std::chrono::milliseconds(500)) return false; if(center){gxCameraTrackingId=stkTrackingId;gx73Reason=stkTrackingId?0u:3u;} if(center) cameraAgeUs=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-stkPoseTime).count();
if(!stkCenterValid || (pressed && !stkRecenterHeld)){ stkCenterYaw=stkPose[0]; stkCenterPitch=stkPose[1]; stkCenterRoll=stkPose[2]; stkCenterPos[0]=stkPose[3]; stkCenterPos[1]=stkPose[4]; stkCenterPos[2]=stkPose[5]; stkCenterValid=true; GizmoLog("GizmoXR pose recentered"); } stkRecenterHeld=pressed; if(center){center[0]=stkCenterYaw; center[1]=stkCenterPitch; center[2]=stkCenterRoll; p[0]=stkPose[0];}else{p[0]=STKWrapYaw(stkPose[0]-stkCenterYaw);} p[1]=stkPose[1]; p[2]=stkPose[2]; const float dx=stkPose[3]-stkCenterPos[0], dy=stkPose[4]-stkCenterPos[1], dz=stkPose[5]-stkCenterPos[2]; const float a=-stkCenterYaw*3.14159265358979323846f/180.0f, c=std::cos(a), q=std::sin(a); p[3]=c*dx+q*dz; p[4]=dy; p[5]=-q*dx+c*dz; return true; }
// GX52: read once at first race. A plain text file containing "native" selects A/B baseline.
extern "C" bool GX52NativeRequested(){
    try {
        std::wstring path(Windows::Storage::ApplicationData::Current->LocalFolder->Path->Data());
        path+=L"\\gx52-native.txt";
        FILE* f=nullptr;
        if(_wfopen_s(&f,path.c_str(),L"rb")==0 && f){
            fclose(f);
            return true;
        }
        return false;
    } catch (...) {return true;}
}
extern "C" long long GX52Clock(){return GX42::nowUs();}
static thread_local unsigned long long gx75Draw=0;
static thread_local long long gx75SkinUs=0;
static thread_local unsigned gx75Calls=0,gx75Repeats=0;
static thread_local bool gx75Active=false;
static thread_local unsigned gx76Hits=0;
extern "C" void GX76CacheHit(){if(gx75Active)++gx76Hits;}
extern "C" void GX75BeginDraw(){++gx75Draw; gx75SkinUs=0; gx75Calls=0; gx75Repeats=0; gx75Active=true;}
extern "C" unsigned long long GX75DrawId(){return gx75Active?gx75Draw:0;}
extern "C" void GX75SkinRecord(long long us,bool repeated){if(!gx75Active)return; gx75SkinUs+=us; ++gx75Calls; if(repeated)++gx75Repeats;}
extern "C" void GX75EndDraw(){if(!gx75Active)return; gx75Active=false; static thread_local GX42::Metric skinTime; static thread_local unsigned draws=0,calls=0,repeats=0; skinTime.record("GX75_skin",gx75SkinUs); calls+=gx75Calls; repeats+=gx75Repeats; if(++draws==300){char msg[192]; sprintf_s(msg,sizeof(msg),"GX75 draws=300 calls=%u repeats=%u avgCalls=%.2f repeatPct=%.2f",calls,repeats,calls/300.0,calls?100.0*repeats/calls:0.0); GizmoLog(msg); sprintf_s(msg,sizeof(msg),"GX76 draws=300 executed=%u skipped=%u savedPct=%.2f",calls,gx76Hits,(calls+gx76Hits)?100.0*gx76Hits/(calls+gx76Hits):0.0); GizmoLog(msg); gx76Hits=0; draws=calls=repeats=0;}}
extern "C" void GX74Record(int stage,long long elapsed){static thread_local GX42::Metric metrics[5]; static const char* const names[5]={"GX74_scene","GX74_reconstruct","GX74_readback","GX74_map","GX74_copy"}; if(stage>=0 && stage<5) metrics[stage].record(names[stage],elapsed);}
extern "C" void GX52Stats(long long start,bool wide){
    static thread_local GX42::Metric nativeTime,wideTime;
    if(wide)wideTime.record("wide_cpu_submit",GX42::nowUs()-start);
    else nativeTime.record("native_cpu_submit",GX42::nowUs()-start);
}

extern "C" bool GizmoXRGetPose(float* p){ return GizmoXRGetCameraPose(p,nullptr); }
extern "C" bool GizmoXRIsPoseReady(){ std::lock_guard<std::mutex> lock(stkPoseMutex); return Clock::now()-stkPoseTime<=std::chrono::milliseconds(500); }
static void STKStartPose(){ using namespace Windows::Foundation; using namespace concurrency;
using namespace Windows::Networking::Sockets; static DatagramSocket^ gizmoSocket = nullptr; try { gizmoSocket = ref new DatagramSocket(); gizmoSocket->MessageReceived += ref new TypedEventHandler<DatagramSocket^, DatagramSocketMessageReceivedEventArgs^>([](DatagramSocket^, DatagramSocketMessageReceivedEventArgs^ args) { try { auto r=args->GetDataReader(); unsigned int n=r->UnconsumedBufferLength; if(n==0 || n>128) return; auto msg=r->ReadString(n);
    auto remote87=args->RemoteAddress;
    if(!remote87 || remote87->Type!=Windows::Networking::HostNameType::Ipv4)return;
    auto ip87=remote87->RawName;
    if(!GX87Incoming(ip87->Data(),msg->Data(),n))return;
    float yaw=0,pitch=0,roll=0,x=0,y=0,z=0; wchar_t extra; unsigned long long trackingId=0; bool seven=swscanf_s(msg->Data(),L"%f,%f,%f,%f,%f,%f,%llu %lc",&yaw,&pitch,&roll,&x,&y,&z,&trackingId,&extra,1u)==7 && trackingId!=0; bool six=!seven &&swscanf_s(msg->Data(),L"%f,%f,%f,%f,%f,%f %lc",&yaw,&pitch,&roll,&x,&y,&z,&extra,1u)==6; bool legacy=!seven && !six && swscanf_s(msg->Data(),L"%f,%f,%f %lc",&yaw,&pitch,&roll,&extra,1u)==3; if(legacy){x=y=z=0;} if((seven || six || legacy) && yaw>=-180 && yaw<=180 && pitch>=-90 && pitch<=90 && roll>=-180 && roll<=180 && x>=-3 && x<=3 && y>=-3 && y<=3 && z>=-3 && z<=3){
    {
        std::lock_guard<std::mutex> session87(gx87Mutex);
        if(gx87Active!=ip87->Data())return;
        STKSetPose(yaw,pitch,roll,x,y,z,seven?trackingId:0);
    } static std::atomic<unsigned> posePackets{0}; unsigned count=++posePackets; if(count==1 || count%120==0){char buf[160]; sprintf_s(buf,sizeof(buf),"GX pose received #%u yaw=%.2f pitch=%.2f roll=%.2f x=%.3f y=%.3f z=%.3f",count,yaw,pitch,roll,x,y,z); GizmoLog(buf);}  } else { GizmoLog("GizmoXR invalid pose packet"); } } catch (...) { GizmoLog("GizmoXR pose read failed"); } }); create_task(gizmoSocket->BindServiceNameAsync("9000")).then([](task<void> t) { try { t.get(); GizmoLog("GizmoXR UDP 9000 listening"); } catch (Platform::Exception^ e) { char buf[128]; sprintf_s(buf, sizeof(buf), "UDP bind failed: 0x%08X", static_cast<unsigned int>(e->HResult)); GizmoLog(buf); } catch (...) { GizmoLog("UDP bind failed"); } }); } catch (...) { GizmoLog("UDP initialization failed"); }
}
static bool GX53Replaceable(const GXState& state) {
    return state.raw.size()==1 && state.raw.front().gx53Wide &&
           !state.raw.front().mono && !state.raw.front().shared;
}
static bool GX53Wanted(bool stereo) {
    static const bool poseStarted=[](){ STKStartPose(); return true; }();
    auto now=Clock::now();
    if(stkStream && stkStream->encoderDone.load() && stkStream->senderDone.load()) {
        stkStream.reset();
        GizmoLog("GX41 workers finished; retry eligible after cooldown");
    }
    if(!stkStream && now>=stkRetry) {
        std::wstring host87,hello87;
        if(!GX87Take(host87,hello87))return false;
        stkRetry=now+std::chrono::seconds(3);
        stkStream=std::make_shared<GXState>();
        stkStream->host87=host87;
        stkStream->hello87=hello87;
        GizmoLog("GX87 discovery received, connecting");
        auto state=stkStream;
        concurrency::create_task([state](){GXSend(state);});
        concurrency::create_task([state](){GXEncode(state);});
        GizmoLog("STK GizmoXR streaming started");
    }
    if(!stkStream || stkStream->stop.load() || !stkStream->encoderReady.load()) return false; static unsigned requests=0,accepted=0,timerSkips=0,queueSkips=0; static auto reportStart=now; auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(now-reportStart).count(); if(ms>=5000){ char msg[256]; sprintf_s(msg,sizeof(msg),"GX FPS DIAG requestFPS=%.2f acceptedFPS=%.2f requests=%u accepted=%u timerSkips=%u queueSkips=%u",requests*1000.0/ms,accepted*1000.0/ms,requests,accepted,timerSkips,queueSkips); GizmoLog(msg); requests=accepted=timerSkips=queueSkips=0; reportStart=now; } ++requests; const auto gxPeriod=std::chrono::microseconds(1000000/GXRate); if(now+std::chrono::milliseconds(2)<stkStream->next){++timerSkips;return false;}
    if(stkStream->next<=now-gxPeriod) stkStream->next=now+gxPeriod; else stkStream->next+=gxPeriod;
    std::lock_guard<std::mutex> lock(stkStream->mutex);
    if(stkStream->raw.size()<GXRawLimit){++accepted;return true;}
    // A queued wide frame may be consumed while we render the next one.
    if(stereo && GX53Replaceable(*stkStream)){
        ++stkStream->gx53Overlap;
        ++accepted;
        return true;
    }
    ++queueSkips;
    return false;
}
extern "C" bool GizmoXRFrameWanted(){return GX53Wanted(false);}
extern "C" bool GX53StereoWanted(){return GX53Wanted(true);}
static bool GX53Enqueue(GXState& state,GXFrame& frame,bool wide){
    // Caller holds state.mutex. Swap releases old pixel storage after unlocking.
    if(state.stop.load())return false;
    frame.gx53Wide=wide;
    if(state.raw.size()>=GXRawLimit){
        if(!wide || !GX53Replaceable(state)){
            ++state.gx53Blocked;
            return false;
        }
        frame.queued=GX42::nowUs();
        std::swap(state.raw.front(),frame);
        ++state.gx53Replaced;
    }else{
        frame.queued=GX42::nowUs();
        state.raw.push_back(std::move(frame));
    }
    if(wide)++state.gx53WideCount;
    return true;
}
extern "C" void GizmoXRSubmitStereoBGRA(const unsigned char* pixels,const unsigned char* right,int width,int height) {
    if(!stkStream || !pixels || !right || width<=0 || height<=0 || width>4096 || height>4096 || stkStream->stop.load()) return;
    static int lastMode=-1; int mode=(pixels!=right)?1:0; if(mode!=lastMode){lastMode=mode; GizmoLog(mode?"GX stereo diagnostic: TWO EYE BUFFERS":"GX stereo diagnostic: MONO FALLBACK");}
    GXFrame frame; frame.mono=(mode==0); frame.packStart=GX42::nowUs(); frame.pixels.resize(GXWidth*GXHeight*4);
    for(unsigned y=0;y<GXHeight;++y) {
        const auto* src=pixels+(height-1-y*height/GXHeight)*width*4;
        auto* dst=frame.pixels.data()+y*GXWidth*4;
        for(unsigned x=0;x<GXWidth/2;++x) std::memcpy(dst+x*4,src+(x*width/(GXWidth/2))*4,4);
        const auto* rsrc=right+(height-1-y*height/GXHeight)*width*4; for(unsigned x=0;x<GXWidth/2;++x) std::memcpy(dst+GXWidth*2+x*4,rsrc+(x*width/(GXWidth/2))*4,4);
    }
    static unsigned int gxStereoDumpCount=0;
if(mode==1 && ++gxStereoDumpCount==30){
    try {
        unsigned char header[54]={}; header[0]=66; header[1]=77; header[10]=54; header[14]=40; header[26]=1; header[28]=32;
        unsigned int bytes=static_cast<unsigned int>(frame.pixels.size()), total=54+bytes; int w=GXWidth,h=-static_cast<int>(GXHeight);
        std::memcpy(header+2,&total,4); std::memcpy(header+18,&w,4); std::memcpy(header+22,&h,4); std::memcpy(header+34,&bytes,4);
        std::wstring path(Windows::Storage::ApplicationData::Current->LocalFolder->Path->Data()); path+=L"\\gizmoxr-stereo.bmp";
        FILE* f=nullptr; if(_wfopen_s(&f,path.c_str(),L"wb")==0){
            bool ok=fwrite(header,1,54,f)==54 && fwrite(frame.pixels.data(),1,bytes,f)==bytes; if(fclose(f)!=0) ok=false; GizmoLog(ok?"GX stereo screenshot saved":"GX stereo screenshot write failed");
        } else GizmoLog("GX stereo screenshot open failed");
        GizmoLog(std::memcmp(pixels,right,static_cast<size_t>(width)*height*4)==0?"GX eye pixels IDENTICAL":"GX eye pixels DIFFERENT");
    } catch (...) { GizmoLog("GX stereo screenshot failed"); }
}
{ std::lock_guard<std::mutex> lock(stkStream->mutex); if(stkStream->raw.size()>=GXRawLimit) return; frame.queued=GX42::nowUs(); stkStream->raw.push_back(std::move(frame)); }
    stkStream->cv.notify_all();
    if(++stkStream->captured==1 || stkStream->captured%120==0) { char msg[128]; sprintf_s(msg,sizeof(msg),"STK captured=%u source=%dx%d",stkStream->captured,width,height); GizmoLog(msg); }
}

static void GX53Packed(const unsigned char* pixels,int width,int height,bool wide,unsigned long long trackingId=0){
    if(!stkStream || !pixels || width!=GXWidth || height!=GXHeight || stkStream->stop.load())return;
    if(wide)
    {
    // GX73: sample transitions and every 120th event. Never substitute a pose.
    static thread_local unsigned events73=0,zero73=0,mono73=0,previous73=99;
    const unsigned long long id73=trackingId;
    const unsigned reason73=0u;
    const unsigned kind73=(false)?2u:(id73?1u:0u);
    ++events73;
    if(kind73==2)++mono73;
    if(kind73==0)++zero73;
    if(kind73!=previous73 || events73%120==0 || (kind73==0 && zero73%30==1)){
        char line73[224];
        sprintf_s(line73,sizeof(line73),"GX73 wide n=%u state=%s id=%llu zero=%u mono=%u reason=%u",
                  events73,kind73==2?"mono":(kind73?"valid":"zero"),id73,zero73,mono73,reason73);
        GizmoLog(line73);
    }
    previous73=kind73;
    }
    GXFrame frame; frame.trackingId=trackingId;
    frame.packStart=GX42::nowUs();
    frame.pixels.assign(pixels,pixels+static_cast<size_t>(GXWidth)*GXHeight*4);
    if(wide) GX74Record(4,GX42::nowUs()-frame.packStart);
    {
        std::lock_guard<std::mutex> lock(stkStream->mutex);
        if(!GX53Enqueue(*stkStream,frame,wide))return;
    }
    stkStream->cv.notify_all();
    if(++stkStream->captured==1 || stkStream->captured%120==0){
        char msg[128];
        sprintf_s(msg,sizeof(msg),"GX43 GPU packed captured=%u",stkStream->captured);
        GizmoLog(msg);
    }
    if(wide && (stkStream->gx53WideCount==1 || stkStream->gx53WideCount%300==0)){
        char msg[160];
        sprintf_s(msg,sizeof(msg),"GX53 wide=%u overlap=%u replaced=%u blocked=%u",
            stkStream->gx53WideCount,stkStream->gx53Overlap,stkStream->gx53Replaced,stkStream->gx53Blocked);
        GizmoLog(msg);
    }
}
extern "C" void GizmoXRSubmitPackedBGRA(const unsigned char* pixels,int width,int height){
    GX53Packed(pixels,width,height,false);
}
extern "C" void GX53SubmitWide(const unsigned char* pixels,int width,int height,unsigned long long trackingId){
    GX53Packed(pixels,width,height,true,trackingId);
}

extern "C" void GizmoXRSubmitBGRA(const unsigned char* pixels,int width,int height) { GizmoXRSubmitStereoBGRA(pixels,pixels,width,height); }


// Positive BMP height matches OpenGL's bottom-up rows. Raw depth is nonlinear.
extern "C" void GX49SaveDepth(const float* z, int w, int h) {
    if (!z || w<1 || h<1 || w>4096 || h>4096) return;
    try {
        std::wstring path(Windows::Storage::ApplicationData::Current->LocalFolder->Path->Data());
        path += L"\\gizmoxr-depth.bmp";
        unsigned char hdr[54]={};
        hdr[0]='B'; hdr[1]='M'; hdr[10]=54; hdr[14]=40; hdr[26]=1; hdr[28]=32;
        unsigned bytes=4u*w*h, total=54+bytes;
        std::memcpy(hdr+2,&total,4); std::memcpy(hdr+18,&w,4);
        std::memcpy(hdr+22,&h,4); std::memcpy(hdr+34,&bytes,4);
        FILE* f=nullptr;
        if (_wfopen_s(&f,path.c_str(),L"wb")!=0 || !f) {
            GizmoLog("GX49 depth open failed"); return;
        }
        bool ok=fwrite(hdr,1,54,f)==54;
        unsigned char row[4096*4];
        float lo=1.f, hi=0.f;
        int valid=0;
        for (int y=0; ok && y<h; ++y) {
            for (int x=0; x<w; ++x) {
                float d=z[y*w+x];
                unsigned char grey=0;
                if (d>=0.f && d<=1.f) {
                    ++valid;
                    if (d<lo) lo=d;
                    if (d>hi) hi=d;
                    // Boost contrast near 1.0 without clipping close objects.
                    float a=(1.f-d)*256.f;
                    grey=static_cast<unsigned char>(255.f*a/(1.f+a)+0.5f);
                }
                row[4*x]=row[4*x+1]=row[4*x+2]=grey;
                row[4*x+3]=255;
            }
            ok=fwrite(row,4,w,f)==static_cast<size_t>(w);
        }
        if (fclose(f)!=0) ok=false;
        char msg[192];
        sprintf_s(msg,sizeof(msg),"GX49 depth %s %dx%d valid=%d min=%.7f max=%.7f",
            ok?"saved":"write failed",w,h,valid,lo,hi);
        GizmoLog(msg);
    } catch (...) { GizmoLog("GX49 depth exception"); }
}
// GX50 binary layout: magic, four uint32s, 80 floats, L/R BGRA and L float depth.
extern "C" unsigned char* GX50Storage(unsigned bytes) {
    static std::vector<unsigned char> data;
    try {
        if(!bytes){std::vector<unsigned char>().swap(data);return nullptr;}
        data.resize(bytes);
        return data.data();
    } catch (...) {return nullptr;}
}
extern "C" void GX50Write(unsigned w,unsigned h,unsigned frame,unsigned path,const float* meta) {
    try {
        const unsigned bytes=12u*w*h;
        const unsigned char* data=GX50Storage(bytes);
        if(!data){GizmoLog("GX50 storage unavailable");return;}
        const unsigned header[]={w,h,frame,path};
        std::wstring file(Windows::Storage::ApplicationData::Current->LocalFolder->Path->Data());
        file+=L"\\gizmoxr-pair.bin";
        FILE* f=nullptr;
        if(_wfopen_s(&f,file.c_str(),L"wb")!=0 || !f){GizmoLog("GX50 open failed");return;}
        bool ok=fwrite("GX50PAIR",1,8,f)==8 && fwrite(header,4,4,f)==4 &&
            fwrite(meta,4,80,f)==80 && fwrite(data,1,bytes,f)==bytes;
        if(fclose(f)!=0)ok=false;
        char msg[160];
        sprintf_s(msg,sizeof(msg),"GX50 pair %s renderer=%s frame=%u size=%ux%u",ok?"saved":"write failed",
            path==1?"fixed":(path==2?"shader-forward":"shader-deferred"),frame,w,h);
        GizmoLog(msg);
    } catch (...) {GizmoLog("GX50 save exception");}
}
extern "C" void GX51Write(unsigned w,unsigned h,unsigned frame,unsigned path,const float* meta) {
    try {
        const unsigned bytes=20u*w*h;
        const unsigned char* data=GX50Storage(bytes);
        if(!data){GizmoLog("GX51 storage unavailable");return;}
        const unsigned header[]={w,h,frame,path};
        std::wstring file(Windows::Storage::ApplicationData::Current->LocalFolder->Path->Data());
        file+=L"\\gizmoxr-wide.bin";
        FILE* f=nullptr;
        if(_wfopen_s(&f,file.c_str(),L"wb")!=0 || !f){GizmoLog("GX51 open failed");return;}
        bool ok=fwrite("GX51WIDE",1,8,f)==8 && fwrite(header,4,4,f)==4 &&
            fwrite(meta,4,120,f)==120 && fwrite(data,1,bytes,f)==bytes;
        if(fclose(f)!=0)ok=false;
        char msg[160];
        sprintf_s(msg,sizeof(msg),"GX51 wide %s renderer=%s frame=%u size=%ux%u",ok?"saved":"write failed",
            path==1?"fixed":(path==2?"shader-forward":"shader-deferred"),frame,w,h);
        GizmoLog(msg);
    } catch (...) {GizmoLog("GX51 save exception");}
}
extern "C" void GizmoXRDiagnosticLog(const char* msg) { GizmoLog(msg); }
