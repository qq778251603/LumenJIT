#include <LmApi.h>
#include <vector>
#include <fstream>
#include <string>
#include <windows.h>

#pragma comment(lib, "shell32.lib")

using namespace lumen;

std::vector<unsigned char> read_after_marker_large(const std::string& filepath)
{
    const std::string marker = "$==========@=LVM2>>";
    const size_t mlen = marker.size();
    std::ifstream ifs(filepath, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return {};

    std::streamsize total = ifs.tellg();
    ifs.seekg(0, std::ios::beg);

    const size_t bufsz = mlen + 4096;
    std::vector<char> buf(bufsz);

    for (std::streamsize pos = total - bufsz; pos >= 0; pos -= bufsz - mlen)
    {
        ifs.seekg(pos);
        ifs.read(buf.data(), bufsz);
        size_t got = static_cast<size_t>(ifs.gcount());

        auto it = std::search(buf.begin(), buf.begin() + got, marker.begin(), marker.end());
        if (it != buf.begin() + got)
        {
            std::streamsize marker_end_pos = pos + (it - buf.begin()) + mlen;
            std::vector<unsigned char> res;
            res.resize(static_cast<size_t>(total - marker_end_pos));
            ifs.seekg(marker_end_pos);
            ifs.read(reinterpret_cast<char*>(res.data()), static_cast<std::streamsize>(res.size()));
            return res;
        }
    }
    return {};
}

std::string get_self_filename()
{
    char buf[MAX_PATH]{};
    DWORD len = GetModuleFileNameA(NULL, buf, MAX_PATH);
    if (len == 0 || len == MAX_PATH)
        return "";

    std::string path(buf);
    size_t pos = path.find_last_of("\\/");
    if (pos == std::string::npos)
        return path;
    return path.substr(pos + 1);
}

int RealMain(int argc, char** argv, HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow)
{
    LmVm vm;
    std::vector<const char*> args;
    for (int i = 0; i < argc; i++) {
        args.push_back(argv[i]);
    }

    lvm bc = read_after_marker_large(getAppRoot() + "\\" + get_self_filename());
    if (bc.empty()) return 1;
    
    vm.loadProgram(bc);

    int* ret;
    if (vm.hasFunction("WinMain")){
        ret = (int*)vm.execute("WinMain", {&hInstance, &hPrevInstance, &lpCmdLine, &nCmdShow});
    } else {
        ret = (int*)vm.execute("main", {&args});
    }
    return *ret;
}

//clang++ -O2 EPKWINDOW.cpp exe.res -o wepk.exe -lLumen -Wl,/SUBSYSTEM:WINDOWS
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow)
{
    int argc = 0;
    wchar_t** wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<char*> argvBuf;
    for (int i = 0; i < argc; ++i)
    {
        int sz = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        char* p = new char[sz];
        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, p, sz, nullptr, nullptr);
        argvBuf.push_back(p);
    }
    LocalFree(wargv);

    int r = RealMain(argc, argvBuf.data(), hInstance, hPrevInstance, lpCmdLine, nCmdShow);

    for (auto p : argvBuf) delete[] p;
    return r;
}