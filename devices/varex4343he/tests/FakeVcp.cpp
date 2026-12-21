// Offline contract double, never shipped or used for physical acquisition.
#include <Windows.h>
#define HCPMC_EXPORTS
#include <HcpFuncDefs.h>
#include <HcpErrors.h>
#include <algorithm>
#include <array>
#include <vector>
#include <cstring>
extern "C" __declspec(dllimport) int fake_dependency();
namespace {
int fault=0, mode=0, count=0, stopAfter=0, buffers=0, calls=0, closes=0, calFrames=4, calTick=0, calPhase=0;
DWORD threadId=0;
bool wrongThread=false, grabbing=false, cal=false, ready=false, valid=false;
int radTicks=0; bool radComplete=false;
std::vector<std::vector<WORD>> ring;
std::array<std::vector<WORD>, 3> templates;
int enter() { ++calls; const auto now=GetCurrentThreadId(); if (!threadId) threadId=now; else if(threadId!=now) wrongThread=true; return 0; }
int width() { return mode==1?8:16; }
int height() { return mode==1?6:12; }
}
extern "C" __declspec(dllexport) void fake_fault(int n) { fault=n; }
extern "C" __declspec(dllexport) int fake_thread_error() { return wrongThread; }
extern "C" __declspec(dllexport) int fake_close_count() { return closes; }
extern "C" __declspec(dllexport) int fake_call_count() { return calls; }
extern "C" __declspec(dllexport) void fake_reset() { fault=0; threadId=0; wrongThread=false; mode=0; closes=calls=0; for(auto& t:templates) t.clear(); }
int vip_open_receptor_link(SOpenReceptorLink*) { enter(); fake_dependency(); return fault==1 ? 91 : 0; }
int vip_close_link(int) { enter(); ++closes; grabbing=cal=false; return 0; }
int vip_get_sys_info(SSysInfo* s) { enter(); if(fault==12) return 91; s->NumModes=3; s->MxPixelValue=16383; strcpy_s(s->SysDescription,"FAKE VCP -- OFFLINE TEST ONLY"); auto* h=static_cast<SDeviceInfo1*>(s->DeviceInfoPtr); strcpy_s(h->MacAddress,"FAKE-00-00-01"); return 0; }
int vip_get_mode_info(int id,SModeInfo* s) { enter(); s->ModeNum=id; s->ColsPerFrame=id==1?8:16; s->LinesPerFrame=id==1?6:12; s->ColsPerPixel=s->LinesPerPixel=id==1?2:1; s->FrameRate=30; s->MxAllowedFrameRate=100; s->AnalogGain=2; s->AcqType=id==2?VIP_ACQ_TYPE_ACCUMULATION:VIP_ACQ_TYPE_CONTINUOUS; strcpy_s(s->ModeDescription,"Offline mode"); return 0; }
int vip_get_current_mode(int* out) { enter(); *out=mode; return 0; }
int vip_get_dll_version(char* out,char* names,int size) { enter(); strcpy_s(out,size,"fake-1.0"); strcpy_s(names,size,"FakeSDK -- this output name intentionally exceeds 13 bytes"); return 0; }
int vip_select_mode(int id) { enter(); mode=id; for(auto& t:templates) t.clear(); return 0; }
int vip_set_frame_rate(int,double rate) { enter(); return rate==99?91:0; }
int vip_set_user_sync(int,BOOL) { return enter(); }
int vip_set_num_acq_frames(int,int) { return enter(); }
int vip_get_cal_info(int,SCalInfo* s) { enter(); s->OfstMedian=100; s->GainMedian=200; s->Time=42; return 0; }
int vip_get_correction_settings(SCorrections* s) { enter(); s->Ofst=s->Gain=s->Dfct=TRUE; return fault==11?HCP_OFST_ERR:(fault==14?91:0); }
int vip_set_correction_settings(SCorrections*) { return enter(); }
int vip_fluoro_set_prms(int,void* ptr) { enter(); auto* s=static_cast<SSeqPrms*>(ptr); buffers=s->NumBuffers; if(fault==2) s->NumBuffers=1; stopAfter=s->StopAfterN; ring.assign(buffers,std::vector<WORD>(width()*height())); return 0; }
int vip_fluoro_grabber_start(SAcqPrms*) { enter(); count=0; grabbing=true; return 0; }
int vip_fluoro_grabber_stop() { enter(); grabbing=false; return 0; }
int vip_fluoro_get_prms(int type,void* ptr) {
    enter();
    if(type==HCP_FLU_STATS_PRMS) {
        if(grabbing) return 91; // FP2284 section 4.3.3: statistics are post-acquisition only.
        auto* stats=static_cast<SSeqStats*>(ptr); stats->CaptFrms=count;
        stats->EndIdx=count?(count-1)%buffers:0; return 0;
    }
    if(grabbing && (!stopAfter || count<stopAfter) && fault!=3) {
        const int increment=fault==4?buffers+1:1;
        for(int i=0;i<increment;++i) { ++count; std::fill(ring[(count-1)%buffers].begin(),ring[(count-1)%buffers].end(),WORD(count)); }
    }
    auto* live=static_cast<SLivePrms*>(ptr);
    const bool done=stopAfter && count>=stopAfter;
    live->NumFrames=count+(done?100:0); // grab/display count can advance after finite recording
    live->BufIndex=count?(count-1)%buffers:0;
    live->VideoStatus=done?HCP_REC_GRABBING:HCP_REC_RECORDING;
    live->ErrorCode=fault==5?91:0; live->TotalDrops=fault==6?1:0; return 0;
}
int vip_fluoro_get_buffer_ptr(WORD** out,int index,int) { enter(); *out=fault==7?nullptr:ring[index].data(); return 0; }
int vip_set_num_cal_frames(int,int n) { enter(); calFrames=n; return 0; }
int vip_offset_cal(int) { enter(); cal=true; calPhase=3; calTick=0; return 0; }
int vip_gain_cal_prepare(int,int) { enter(); cal=true; calPhase=0; calTick=0; return 0; }
int vip_sw_handshaking(int signal,BOOL enabled) {
    enter(); if(signal==VIP_SW_PREPARE) { ready=enabled; if(!enabled) valid=false; }
    if(signal==VIP_SW_VALID_XRAYS) { valid=enabled; if(enabled) {radTicks=0; radComplete=false;} if(cal) { calPhase=enabled?1:3; calTick=0; } }
    return 0;
}
int vip_enable_sw_handshaking(BOOL) { return enter(); }
int vip_query_prog_info(int,UQueryProgInfo* out) {
    enter(); auto& q=out->qpi;
    if(cal) {
        if(fault!=8 && (calPhase==1 || calPhase==3)) ++calTick;
        q.NumFrames=calTick; q.ReadyForPulse=calPhase==0 || (calPhase==1 && calTick>=calFrames);
        q.Complete=calPhase==3 && calTick>=calFrames;
    } else { q.ReadyForPulse=ready; q.NumFrames=valid?1:0; q.Complete=valid && ++radTicks>=3; radComplete=q.Complete; }
    return 0;
}
int vip_reset_state() { enter(); cal=grabbing=ready=valid=false; return 0; }
int vip_cal_end() { enter(); cal=false; if(fault==13) fault=12; return 0; }
int vip_get_image(int,int kind,int w,int h,WORD* pixels) {
    enter(); if(kind==VIP_CURRENT_IMAGE) { if(!radComplete) return 91; std::fill(pixels,pixels+w*h,WORD(777)); return 0; }
    if(kind<1 || kind>3) return 91;
    auto& t=templates[kind-1]; if(t.size()!=std::size_t(w*h)) t.assign(w*h,WORD(kind*11));
    std::copy(t.begin(),t.end(),pixels); return 0;
}
int vip_put_image(int,int kind,int w,int h,WORD* pixels) {
    enter(); if(kind<1 || kind>3) return 91;
    templates[kind-1].assign(pixels,pixels+w*h);
    if(fault==9) { fault=0; return 91; } // partial write then fail, rollback must work
    if(fault==10) return 91;
    return 0;
}
