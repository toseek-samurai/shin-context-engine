// The bootstrap test needs a genuine native entry point. Keep the mock
// protocol script in the verified fixture inventory and preserve the child PID.
#include <filesystem>
#include <unistd.h>
#include <vector>

int main(int argc, char** argv) {
    const auto script = std::filesystem::path(argv[0]).parent_path() / "fixture.sh";
    std::vector<const char*> args{"/bin/sh", script.c_str()};
    for (int i = 1; i < argc; ++i) args.push_back(argv[i]);
    args.push_back(nullptr);
    execv(args[0], const_cast<char* const*>(args.data()));
    return 1;
}
