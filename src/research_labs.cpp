#include "research_labs.hpp"
#include "server_jobs.hpp"
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <spawn.h>
#include <stdexcept>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
extern "C" char** environ;
namespace {
using Clock = std::chrono::steady_clock;
Image sample() {
    Image im{257,193,std::vector<std::uint8_t>(257*193*3)};
    for (std::size_t i=0;i<im.pixels.size();++i) im.pixels[i]=(i*19+5)%256;
    return im;
}
struct Sandbox {
    std::string directory, image;
    explicit Sandbox(const std::string& base) {
        std::string path=base+".lab-XXXXXX";
        char* dir=mkdtemp(path.data());
        if (!dir) throw std::runtime_error("cannot create dedicated experiment directory");
        directory=dir; image=directory+"/disk.img";
    }
    ~Sandbox() { std::remove(image.c_str()); rmdir(directory.c_str()); }
};
}

void run_stopped_probe(const std::string& image, const std::string& phase) {
    char program[]="image_mvp", flag[]="--research-probe";
    char* args[]={program,flag,const_cast<char*>(image.c_str()),const_cast<char*>(phase.c_str()),nullptr};
    pid_t pid=-1;
    const int error=posix_spawn(&pid,"/proc/self/exe",nullptr,nullptr,args,environ);
    if (error) throw std::runtime_error("cannot spawn isolated crash probe");
    const auto deadline=Clock::now()+std::chrono::seconds(8);
    int status=0;
    while (Clock::now()<deadline) {
        const pid_t got=waitpid(pid,&status,WNOHANG|WUNTRACED);
        if (got==pid) {
            if (WIFSTOPPED(status) && WSTOPSIG(status)==SIGSTOP) {
                kill(pid,SIGKILL);
                while (waitpid(pid,&status,0)<0 && errno==EINTR) {}
                if (!WIFSIGNALED(status) || WTERMSIG(status)!=SIGKILL) throw std::runtime_error("probe was not SIGKILLed");
                return;
            }
            throw std::runtime_error("probe exited before reaching crash barrier");
        }
        if (got<0 && errno!=EINTR) { kill(pid,SIGKILL); throw std::runtime_error("probe wait failed"); }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    kill(pid,SIGKILL);
    while (waitpid(pid,&status,0)<0 && errno==EINTR) {}
    throw std::runtime_error("crash probe timed out");
}

int research_probe_main(const std::string& image, const std::string& phase) {
    if (phase.rfind("fs_",0)==0) {
        inode_fs::ImageDisk disk(image);
        inode_fs::CrashStage stage;
        if (phase=="fs_before_block_write") stage=inode_fs::CrashStage::before_block_write;
        else if (phase=="fs_after_block_write") stage=inode_fs::CrashStage::after_block_write;
        else if (phase=="fs_before_meta_publish") stage=inode_fs::CrashStage::before_meta_publish;
        else throw std::invalid_argument("invalid storage probe phase");
        disk.set_crash_stage(stage,true);
        disk.mkdir("/jobs/99999");
        disk.write_file("/jobs/99999/partial.rgb",inode_fs::Bytes(12288,0xCD));
        disk.sync();
        return 2;
    }
    if (phase!="zero" && phase!="partial" && phase!="final") throw std::invalid_argument("invalid recovery probe phase");
    {
        ServerJobs jobs(image,std::chrono::milliseconds(120));
        const auto im=sample(); const auto raw=encode_ppm(im);
        const auto id=jobs.submit("alice",std::string(raw.begin(),raw.end()),im,Operation::invert,Priority::normal);
        if (id!=1) throw std::runtime_error("recovery probe requires empty dedicated image");
        const auto deadline=Clock::now()+std::chrono::seconds(6);
        while ((phase=="partial" && jobs.completed_count(id)<2) || (phase=="final" && !jobs.complete(id))) {
            if (Clock::now()>deadline) throw std::runtime_error("probe progress timeout");
            jobs.tick(); std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (phase!="final") { std::raise(SIGSTOP); return 3; }
    }
    inode_fs::ImageDisk disk(image);
    const auto bytes=disk.read_file("/jobs/1/meta.txt");
    std::string meta(bytes.begin(),bytes.end());
    auto pos=meta.find("state=completed");
    if (pos==std::string::npos) throw std::runtime_error("final marker missing");
    meta.replace(pos,15,"state=running");
    disk.write_file("/jobs/1/meta.txt",{meta.begin(),meta.end()}); disk.sync();
    std::raise(SIGSTOP); return 3;
}

std::string run_recovery_experiment(const std::string& base, const std::string& phase) {
    if (phase!="zero" && phase!="partial" && phase!="final") throw std::invalid_argument("phase must be zero, partial or final");
    Sandbox sandbox(base); inode_fs::ImageDisk::format(sandbox.image,4);
    run_stopped_probe(sandbox.image,phase);
    std::size_t before=0;
    { inode_fs::ImageDisk disk(sandbox.image); before=disk.list("/jobs/1/tiles").size(); }
    const auto start=Clock::now();
    ServerJobs recovered(sandbox.image,std::chrono::milliseconds(0));
    while (!recovered.complete(1)) {
        if (Clock::now()-start>std::chrono::seconds(8)) throw std::runtime_error("recovery did not complete");
        recovered.tick();
    }
    const auto expected=encode_ppm(process_serial(sample(),Operation::invert));
    const bool match=recovered.result(1)==expected;
    std::ostringstream out;
    out << "{\"actual_process_crash\":true,\"signal\":9,\"power_loss_test\":false,\"phase\":\"" << phase
        << "\",\"before_committed\":" << before << ",\"total\":20,\"resumed_skipped\":" << recovered.resumed_count(1)
        << ",\"recomputed\":" << 20-recovered.resumed_count(1) << ",\"serial_match\":" << (match?"true":"false")
        << ",\"recovery_ms\":" << std::chrono::duration<double,std::milli>(Clock::now()-start).count()
        << ",\"status\":" << recovered.status(1) << ",\"events\":" << recovered.events(std::nullopt,0)
        << ",\"fsck\":" << recovered.fs_fsck() << '}';
    if (!match) throw std::runtime_error("recovery serial mismatch");
    return out.str();
}
