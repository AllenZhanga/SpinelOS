#include "files_ops.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <chrono>
#include <thread>
#include <sys/stat.h>
#include <unistd.h>

using namespace spinel::files;
namespace fs = std::filesystem;
int failures = 0;
#define CHECK(v) do { if (!(v)) { std::cerr << "FAIL line " << __LINE__ << ": " #v "\n"; ++failures; } } while (0)
void write(const fs::path &p, const std::string &text) { fs::create_directories(p.parent_path()); std::ofstream(p,std::ios::binary)<<text; }
std::string read(const fs::path &p) { std::ifstream in(p,std::ios::binary); return {std::istreambuf_iterator<char>(in),{}}; }
bool no_staging(const fs::path &dir) {
    for (const auto &e : fs::directory_iterator(dir)) if(e.path().filename().string().starts_with(".spinel-transfer-")) return false;
    return true;
}
int main() {
    g_autofree char *temporary=g_dir_make_tmp("spinel-transfer-XXXXXX",nullptr);
    if(!temporary)return 2;
    const fs::path root(temporary),source=root/"资料",target=root/"target";
    fs::create_directories(target);fs::create_directories(source/"empty");
    write(source/"子目录/hello.txt","hello 中文");write(source/"empty.bin","");
    write(root/"outside/sentinel","do not copy or modify");
    fs::create_symlink("missing-target",source/"broken-link");
    fs::create_directory_symlink(root/"outside",source/"external-link");
    fs::create_directory_symlink(".",source/"self-link");
    TransferProgress last;
    TransferOptions options{nullptr,[&](const TransferProgress &p){last=p;}};
    std::vector<fs::path> results;std::string error;
    CHECK(move_or_copy_paths_to_dir({source,source/"子目录/hello.txt"},target,true,results,error,options));
    if(results.empty()){std::cerr<<"copy error: "<<error<<"\n";fs::remove_all(root);return 1;}
    CHECK(results.size()==1 && results[0]==target/source.filename());
    CHECK(read(results[0]/"子目录/hello.txt")=="hello 中文");
    CHECK(fs::is_symlink(fs::symlink_status(results[0]/"broken-link")));
    CHECK(fs::read_symlink(results[0]/"external-link")==root/"outside");
    CHECK(fs::read_symlink(results[0]/"self-link")==".");
    CHECK(last.phase==TransferPhase::Complete);
    CHECK(last.bytes_done==std::string("hello 中文").size() && last.total_bytes==last.bytes_done);
    CHECK(last.total_items==static_cast<unsigned>(std::distance(fs::recursive_directory_iterator(source),fs::recursive_directory_iterator{}))+1);
    CHECK(last.items_done==last.total_items && no_staging(target));
    CHECK(!move_or_copy_paths_to_dir({source},source/"empty",true,results,error,options));
    CHECK(last.phase==TransferPhase::Failed && !error.empty());
    // Existing names, including dangling symlinks, must never be overwritten.
    const auto small=root/"small.txt";write(small,"small");
    fs::create_symlink("still-missing",target/"small.txt");
    CHECK(move_or_copy_paths_to_dir({small},target,true,results,error,options));
    CHECK(results[0].filename()=="small (副本).txt");
    CHECK(fs::read_symlink(target/"small.txt")=="still-missing");
    bool raced=false;
    options.progress=[&](const TransferProgress &p){last=p;if(p.phase==TransferPhase::Finalizing && !raced){raced=true;write(target/"race.txt","existing");}};
    write(root/"race.txt","copied");
    CHECK(move_or_copy_paths_to_dir({root/"race.txt"},target,true,results,error,options));
    CHECK(read(target/"race.txt")=="existing" && read(results[0])=="copied");
    // A same-device directory move is one rename, not a full census/copy.
    fs::create_directory(root/"quick");write(root/"quick/child","keep");
    struct stat before{},after{};stat((root/"quick").c_str(),&before);
    options.progress=[&](const TransferProgress &p){last=p;};
    CHECK(move_or_copy_paths_to_dir({root/"quick"},target,false,results,error,options));
    stat(results[0].c_str(),&after);CHECK(before.st_ino==after.st_ino);
    CHECK(last.total_items==1 && last.total_bytes==0 && !fs::exists(root/"quick"));
    g_autoptr(GCancellable) cancel=g_cancellable_new();
    options.cancellable=cancel;
    options.progress=[&](const TransferProgress &p){last=p;if(p.phase==TransferPhase::Scanning)g_cancellable_cancel(cancel);};
    CHECK(!move_or_copy_paths_to_dir({source},target,true,results,error,options));
    CHECK(last.phase==TransferPhase::Cancelled && results.empty() && no_staging(target));
    // Reject a special file created after the census, and remove the partial
    // directory copy without deleting source data or unrelated destinations.
    g_cancellable_reset(cancel);bool changed=false;
    options.progress=[&](const TransferProgress &p){last=p;if(p.phase==TransferPhase::Transferring && !changed){changed=true;CHECK(mkfifo((source/"late-fifo").c_str(),0600)==0);}};
    CHECK(!move_or_copy_paths_to_dir({source},target,true,results,error,options));
    CHECK(last.phase==TransferPhase::Failed && results.empty() && no_staging(target));
    CHECK(read(source/"子目录/hello.txt")=="hello 中文" && read(root/"outside/sentinel")=="do not copy or modify");
    fs::remove(source/"late-fifo");
    // Cancellation must also remove already copied read-only subdirectories
    // without changing the original directory permissions.
    const auto readonly=root/"readonly";
    for(const char *name:{"one","two"}){
        write(readonly/name/"file","readable");
        fs::permissions(readonly/name,fs::perms::owner_read|fs::perms::owner_exec);
    }
    g_cancellable_reset(cancel);bool protected_copy=false;
    options.progress=[&](const TransferProgress &p){
        last=p;
        if(p.phase!=TransferPhase::Transferring)return;
        for(const auto &stage:fs::directory_iterator(target)){
            if(!stage.path().filename().string().starts_with(".spinel-transfer-"))continue;
            for(const auto &entry:fs::recursive_directory_iterator(stage.path())){
                if(entry.is_directory() && (entry.status().permissions()&fs::perms::owner_write)==fs::perms::none){
                    protected_copy=true;g_cancellable_cancel(cancel);return;
                }
            }
        }
        // Exercise cancellation after directory permissions have been applied,
        // even when fast storage would otherwise finish between UI snapshots.
        std::this_thread::sleep_for(std::chrono::milliseconds(110));
    };
    CHECK(!move_or_copy_paths_to_dir({readonly},target,true,results,error,options));
    CHECK(protected_copy && last.phase==TransferPhase::Cancelled && no_staging(target));
    CHECK((fs::status(readonly/"one").permissions()&fs::perms::owner_write)==fs::perms::none);
    for(const char *name:{"one","two"})fs::permissions(readonly/name,fs::perms::owner_all,fs::perm_options::add);
    g_cancellable_reset(cancel);
    // Different devices force streaming instead of a reflink. Real callbacks
    // must advance within a large file, not only at file boundaries.
    std::string shared_template="/dev/shm/spinel-transfer-XXXXXX";
    char *shared=g_mkdtemp_full(shared_template.data(),0700);
    CHECK(shared!=nullptr);
    if(shared){
        fs::path other(shared);const std::string payload(8*1024*1024,'q');
        const auto large=root/"large.bin";write(large,payload);
        bool partial=false;std::uintmax_t previous=0;unsigned updates=0;
        const auto started=std::chrono::steady_clock::now();
        options.progress=[&](const TransferProgress &p){last=p;if(p.phase==TransferPhase::Transferring){CHECK(p.bytes_done>=previous);updates+=p.bytes_done>previous;previous=p.bytes_done;partial|=p.bytes_done>0&&p.bytes_done<p.total_bytes;}};
        CHECK(move_or_copy_paths_to_dir({large},other,true,results,error,options));
        CHECK(partial && last.bytes_done==payload.size() && read(results[0])==payload);
        const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-started).count();
        CHECK(updates<=static_cast<unsigned>(elapsed/100)+3);
        fs::remove(results[0]);
        // Cancel a cross-device move mid-file: leave its original intact.
        options.progress=[&](const TransferProgress &p){last=p;if(p.phase==TransferPhase::Transferring&&p.bytes_done>0)g_cancellable_cancel(cancel);};
        CHECK(!move_or_copy_paths_to_dir({large},other,false,results,error,options));
        CHECK(last.phase==TransferPhase::Cancelled && read(large)==payload);
        CHECK(results.empty() && fs::is_empty(other));
        // Keep completed roots while rolling back only the unfinished root.
        g_cancellable_reset(cancel);
        options.progress=[&](const TransferProgress &p){last=p;if(p.phase==TransferPhase::Transferring&&p.current==large&&p.bytes_done>=5)g_cancellable_cancel(cancel);};
        CHECK(!move_or_copy_paths_to_dir({small,large},other,true,results,error,options));
        CHECK(results.size()==1 && read(other/"small.txt")=="small");
        CHECK(!fs::exists(other/"large.bin") && no_staging(other));
        g_cancellable_reset(cancel);options.progress=[&](const TransferProgress &p){last=p;};
        CHECK(move_or_copy_paths_to_dir({large},other,false,results,error,options));
        CHECK(!fs::exists(large) && read(results[0])==payload && no_staging(other));
        // A producer adding data after the census/copy must not lose it to a
        // recursive deletion of the source after cross-device publication.
        const auto changing = root / "changing";
        write(changing / "original", "copied data");
        bool added = false;
        options.progress = [&](const TransferProgress &p) {
            last = p;
            if (p.phase == TransferPhase::Finalizing && !added) { added = true; write(changing / "new", "new data"); }
        };
        CHECK(!move_or_copy_paths_to_dir({changing}, other, false, results, error, options));
        CHECK(added && last.phase == TransferPhase::Failed && results.size() == 1);
        CHECK(read(changing / "new") == "new data" && read(other / "changing/original") == "copied data");
        CHECK(!fs::exists(other / "changing/new") && no_staging(other));
        const auto edited = root / "edited.txt";
        write(edited, "before"); added = false;
        options.progress = [&](const TransferProgress &p) {
            last = p;
            if (p.phase == TransferPhase::Finalizing && !added) { added = true; write(edited, "updated source content"); }
        };
        CHECK(!move_or_copy_paths_to_dir({edited}, other, false, results, error, options));
        CHECK(read(edited) == "updated source content" && read(other / "edited.txt") == "before" && no_staging(other));
        fs::remove_all(other);
    }
    fs::remove_all(root);
    if(!failures)std::cout<<"PASS byte/item progress, directory/symlink copy, no-overwrite, fast rename, streaming moves and cancellation rollback\n";
    return failures?1:0;
}
