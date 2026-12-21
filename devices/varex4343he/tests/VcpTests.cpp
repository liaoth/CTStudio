#include <varex4343he/Detector.h>
#include <Windows.h>
#include <iostream>
#include <fstream>
#include <thread>
#include <stdexcept>
using namespace varex4343he;
using namespace std::chrono_literals;
namespace fs=std::filesystem;
#define CHECK(x) do { if(!(x)) throw std::runtime_error(std::string("check failed at line ")+std::to_string(__LINE__)+": " #x); } while(0)
Result wait(std::future<Result> r) { CHECK(r.wait_for(3s)==std::future_status::ready); return r.get(); }
void until(auto predicate) { const auto end=std::chrono::steady_clock::now()+3s; while(!predicate() && std::chrono::steady_clock::now()<end) std::this_thread::sleep_for(2ms); CHECK(predicate()); }
int main(int argc,char** argv) {
    fs::path scratch;
    try {
        CHECK(argc==3);
        const fs::path fakeDir=fs::absolute(argv[1]), missingDir=fs::absolute(argv[2]);
        scratch=fs::temp_directory_path()/("varex-sdk-test-"+std::to_string(GetCurrentProcessId()));
        CHECK(!fs::exists(scratch)); fs::create_directories(scratch/"source");
        std::ofstream(scratch/"source/HcpConfig.ini") << "fake=true\n";
        ConnectionOptions o; o.configurationDirectory=scratch/"source"; o.workingDirectory=scratch/"work";
        // Test missing dependencies before loading the valid DLL into this process.
        fs::create_directory(scratch/"dependency-missing");
        fs::copy_file(fakeDir/"VirtCp64.dll",scratch/"dependency-missing/VirtCp64.dll");
        o.sdkDirectory=scratch/"dependency-missing";
        { Detector d(makeVcpBackend()); auto r=wait(d.connect(o)); CHECK(r.code==ErrorCode::SdkUnavailable); CHECK(r.nativeCode==ERROR_MOD_NOT_FOUND); }
        o.sdkDirectory=scratch/"absent";
        { Detector d(makeVcpBackend()); CHECK(wait(d.connect(o)).code==ErrorCode::SdkUnavailable); }
        o.sdkDirectory=missingDir;
        { Detector d(makeVcpBackend()); auto r=wait(d.connect(o)); CHECK(r.code==ErrorCode::SdkUnavailable); CHECK(r.message.find("vip_open_receptor_link")!=std::string::npos); }
        o.sdkDirectory=fakeDir;
        HMODULE dll=LoadLibraryExW((fakeDir/L"VirtCp64.dll").c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        CHECK(dll);
        auto fault=reinterpret_cast<void(*)(int)>(GetProcAddress(dll,"fake_fault"));
        auto reset=reinterpret_cast<void(*)()>(GetProcAddress(dll,"fake_reset"));
        auto threadError=reinterpret_cast<int(*)()>(GetProcAddress(dll,"fake_thread_error"));
        auto closes=reinterpret_cast<int(*)()>(GetProcAddress(dll,"fake_close_count"));
        CHECK(fault && reset && threadError && closes);
        reset(); fault(1);
        { Detector d(makeVcpBackend()); CHECK(wait(d.connect(o)).code==ErrorCode::SdkError); CHECK(d.snapshot().state==State::Disconnected); }
        CHECK(closes()>=1); reset();
        {
            Detector d(makeVcpBackend()); CHECK(wait(d.connect(o)));
            auto info=d.snapshot().device; CHECK(info.modes.size()==3); CHECK(info.calibration.available); CHECK(info.modes[0].validBits==14);
            { Detector other(makeVcpBackend()); CHECK(wait(other.connect(o)).code==ErrorCode::Busy); }
            AcquisitionOptions a; a.frameRate=30; a.frameCount=4;
            CHECK(wait(d.configure(a))); CHECK(wait(d.setCorrections({false,true,true})));
            CHECK(wait(d.start()));
            for(int i=1;i<=4;++i) { auto frame=d.waitFrame(1s); CHECK(frame); CHECK(frame->sequence==i); CHECK(frame->pixels->front()==i); }
            until([&]{return d.snapshot().state==State::Ready;});
            // Failed native configure restores the previous mode/rate.
            a.mode=1; a.frameRate=99; CHECK(!wait(d.configure(a))); CHECK(d.snapshot().state==State::Ready); CHECK(d.snapshot().device.selectedMode==0);
            a.mode=0; a.frameRate=30; a.frameCount=100; a.queueBytes=16*12*2*4;
            // Finite streaming need not fit the entire capture into the SDK ring.
            a.sdkRingBytes = 16*12*2*4;
            CHECK(wait(d.configure(a))); CHECK(wait(d.start())); CHECK(wait(d.stop()));
            a.sdkRingBytes = 16*12*2*2;
            CHECK(wait(d.configure(a))); CHECK(wait(d.start()).code==ErrorCode::InvalidArgument);
            a.sdkRingBytes = 0;
            a.frameCount=4; CHECK(wait(d.configure(a))); fault(2); CHECK(wait(d.start()).code==ErrorCode::BufferOverflow); fault(0);
            a.frameCount=1; CHECK(wait(d.configure(a))); CHECK(wait(d.start())); auto retained=d.waitFrame(1s); CHECK(retained);
            until([&]{return d.snapshot().state==State::Ready;}); CHECK(retained->pixels->front()==1);
            // Software trigger is implemented via RAD handshake, never the N/A signal_frame_start.
            a.mode=2; a.trigger=Trigger::Software; CHECK(wait(d.configure(a))); CHECK(wait(d.start())); CHECK(wait(d.trigger()));
            auto rad=d.waitFrame(1s); CHECK(rad && rad->pixels->front()==777); until([&]{return d.snapshot().state==State::Ready;});
            a.mode=0; a.trigger=Trigger::FreeRunning; CHECK(wait(d.configure(a)));
            CalibrationOptions c; c.frames=4; CHECK(wait(d.calibrate(c))); until([&]{return d.snapshot().state==State::Ready;}); CHECK(d.snapshot().calibration.stage==CalibrationStage::Completed);
            c.kind=CalibrationKind::Gain; CHECK(wait(d.calibrate(c))); until([&]{return d.snapshot().calibration.stage==CalibrationStage::AwaitingXRayOn;});
            CHECK(!wait(d.confirmXRay(false))); CHECK(wait(d.confirmXRay(true))); until([&]{return d.snapshot().calibration.stage==CalibrationStage::AwaitingXRayOff;});
            CHECK(wait(d.confirmXRay(false))); until([&]{return d.snapshot().state==State::Ready;});
            fault(11); CHECK(wait(d.query())); // Offset template warning is nonfatal.
            CHECK(wait(d.start())); CHECK(wait(d.stop()));
            fault(14); auto nativeError=wait(d.start());
            CHECK(nativeError.code==ErrorCode::SdkError && nativeError.nativeCode==91);
            fault(11);
            CHECK(wait(d.setCorrections({false,false,false}))); fault(0);
            CHECK(wait(d.exportTemplate(TemplateKind::Gain,scratch/"gain")));
            CHECK(wait(d.importTemplate(TemplateKind::Gain,scratch/"gain")));
            { std::fstream input(scratch/"gain/template.bin",std::ios::binary|std::ios::in|std::ios::out); const unsigned short changed=99; input.write(reinterpret_cast<const char*>(&changed),2); }
            fault(9); CHECK(!wait(d.importTemplate(TemplateKind::Gain,scratch/"gain"))); CHECK(d.snapshot().state==State::Ready);
            CHECK(wait(d.exportTemplate(TemplateKind::Gain,scratch/"restored")));
            { std::ifstream verify(scratch/"restored/template.bin",std::ios::binary); unsigned short pixel=0; verify.read(reinterpret_cast<char*>(&pixel),2); CHECK(pixel==22); }
            CHECK(wait(d.importTemplate(TemplateKind::Gain,scratch/"gain"))); // persist changed pixel 99
            CHECK(wait(d.exportTemplate(TemplateKind::Defect,scratch/"defect"))); CHECK(wait(d.importTemplate(TemplateKind::Defect,scratch/"defect")));
            c.kind=CalibrationKind::Offset; c.stageTimeout=50ms; fault(8); CHECK(wait(d.calibrate(c))); until([&]{return d.snapshot().state==State::Faulted;}); CHECK(d.snapshot().lastError.code==ErrorCode::Timeout);
            CHECK(wait(d.disconnect())); CHECK(retained->pixels->front()==1); CHECK(!threadError());
        }
        reset();
        {
            Detector d(makeVcpBackend()); CHECK(wait(d.connect(o)));
            CHECK(wait(d.exportTemplate(TemplateKind::Gain,scratch/"reconnected")));
            { std::ifstream verify(scratch/"reconnected/template.bin",std::ios::binary); unsigned short pixel=0; verify.read(reinterpret_cast<char*>(&pixel),2); CHECK(pixel==99); }
            AcquisitionOptions a; a.frameRate=30; a.frameCount=0;
            CHECK(wait(d.configure(a))); fault(4); CHECK(wait(d.start())); until([&]{return d.snapshot().state==State::Faulted;}); CHECK(d.snapshot().lastError.code==ErrorCode::FrameLost); CHECK(wait(d.disconnect()));
        }
        reset();
        {
            Detector d(makeVcpBackend()); CHECK(wait(d.connect(o))); AcquisitionOptions a; a.frameRate=30; a.frameCount=1; CHECK(wait(d.configure(a))); fault(6); CHECK(wait(d.start())); until([&]{return d.snapshot().state==State::Faulted;}); CHECK(d.snapshot().lastError.code==ErrorCode::FrameLost); CHECK(wait(d.disconnect()));
        }
        reset();
        {
            Detector d(makeVcpBackend()); CHECK(wait(d.connect(o)));
            CalibrationOptions c; c.kind=CalibrationKind::Gain; c.frames=4; c.stageTimeout=1s;
            CHECK(wait(d.calibrate(c)));
            until([&]{return d.snapshot().calibration.stage==CalibrationStage::AwaitingXRayOn;});
            CHECK(wait(d.confirmXRay(true)));
            until([&]{return d.snapshot().calibration.stage==CalibrationStage::AwaitingXRayOff;});
            fault(13); CHECK(wait(d.confirmXRay(false)));
            until([&]{return d.snapshot().state==State::Faulted;}); // cal_end succeeded but metadata query failed
            CHECK(wait(d.disconnect()));
        }
        reset();
        {
            Detector d(makeVcpBackend()); CHECK(wait(d.connect(o)));
            CHECK(wait(d.exportTemplate(TemplateKind::Gain,scratch/"after-calibration")));
            { std::ifstream verify(scratch/"after-calibration/template.bin",std::ios::binary); unsigned short pixel=0; verify.read(reinterpret_cast<char*>(&pixel),2); CHECK(pixel==22); } // obsolete override 99 must NOT replay
            CHECK(wait(d.disconnect()));
        }
        FreeLibrary(dll);
        fs::remove_all(scratch);
        std::cout << "PASS SDK loader, dependency/symbol errors, session isolation, native configure rollback, finite capture, buffer budgets, RAD handshake, calibration, templates, timeout, frame loss and worker affinity\n";
        return 0;
    } catch(const std::exception& e) { std::cerr<<e.what()<<'\n'; if(!scratch.empty()) { std::error_code ec; fs::remove_all(scratch,ec); } return 1; }
}
