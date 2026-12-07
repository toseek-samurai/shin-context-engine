class UpdateProgressViewer {
    struct Pipe {
        std::mutex mutex;
        NSFileHandle* output=nil;
        int descriptor=-1;
        ReleaseUpdateStep last=ReleaseUpdateStep::preparing;
        std::chrono::steady_clock::time_point written{};
    };
    std::shared_ptr<Pipe> pipe_;
    NSTask* task_=nil;
public:
    UpdateProgressViewer(const fs::path& prefix,const std::string& version,const std::string& language,bool enabled) {
        (void)prefix;
        if(!enabled)return;
        @try {
            NSPipe* channel=[NSPipe pipe];
            const int descriptor=channel.fileHandleForWriting.fileDescriptor;
            if(::fcntl(descriptor,F_SETFL,O_NONBLOCK)!=0 || ::fcntl(descriptor,F_SETNOSIGPIPE,1)!=0 ||
                ::fcntl(descriptor,F_SETFD,FD_CLOEXEC)!=0)return;
            task_=[NSTask new];task_.executableURL=[NSURL fileURLWithPath:ns(current_executable_path().string())];
            task_.arguments=@[@"--update-progress",ns(version),ns(language.empty() ? "en" : language)];
            task_.standardInput=channel;task_.standardOutput=[NSFileHandle fileHandleWithNullDevice];task_.standardError=[NSFileHandle fileHandleWithNullDevice];
            if(![task_ launchAndReturnError:nullptr])return;
            [channel.fileHandleForReading closeFile];
            pipe_=std::make_shared<Pipe>();pipe_->output=channel.fileHandleForWriting;pipe_->descriptor=descriptor;
            sink()({ReleaseUpdateStep::preparing});
        } @catch(NSException*) { /* Progress is optional; native acknowledgement and outcome remain authoritative. */ }
    }
    ReleaseUpdateProgressSink sink() const {
        if(!pipe_)return {};
        return [pipe=pipe_](ReleaseUpdateProgress value) {
            try {
                std::lock_guard lock(pipe->mutex);
                if(pipe->descriptor<0)return;
                const auto now=std::chrono::steady_clock::now();
                if(value.step==ReleaseUpdateStep::downloading && pipe->last==value.step && value.received<value.total &&
                    now-pipe->written<std::chrono::milliseconds(100))return;
                const auto line=update_progress_frame(value).dump()+"\n";
                // A slow/closed window must never block or abort the updater.
                (void)::write(pipe->descriptor,line.data(),line.size());
                pipe->last=value.step;pipe->written=now;
            } catch(...) { /* Observation cannot alter update behavior. */ }
        };
    }
    ~UpdateProgressViewer() {
        @try {
            if(pipe_) {std::lock_guard lock(pipe_->mutex);pipe_->descriptor=-1;[pipe_->output closeFile];}
            const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(1);
            while(task_.running && std::chrono::steady_clock::now()<end)std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if(task_.running) {
                [task_ terminate]; // Only this helper's own read-only viewer.
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                if(task_.running)(void)::kill(task_.processIdentifier,SIGKILL);
            }
            if(task_)[task_ waitUntilExit];
        } @catch(NSException*) { /* Native outcome is already saved. */ }
    }
};
struct RelaunchMonitor {
    fs::path prefix; bool active=false;
    ~RelaunchMonitor() {
        if(!active)return;
        @try {
            NSTask* task=[NSTask new];task.executableURL=[NSURL fileURLWithPath:@"/usr/bin/open"];
            task.arguments=@[ns((prefix/"Shin Monitor.app").string())];
            task.standardOutput=[NSFileHandle fileHandleWithNullDevice];task.standardError=[NSFileHandle fileHandleWithNullDevice];
            [task launchAndReturnError:nullptr];
        } @catch(NSException*) { /* The durable outcome remains available to the next explicit launch. */ }
    }
};
