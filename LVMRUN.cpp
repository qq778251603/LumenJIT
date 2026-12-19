#include "LmApi.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <regex>
#include <set>
#include <string>
#include <vector>
#include <windows.h>
#pragma comment(lib, "user32.lib")

namespace fs = std::filesystem;

std::string getModuleDir(const std::string &file) {
  return fs::path(file).parent_path().string();
}

using LmdEntry = void *(*)(void *LVM);
static std::vector<HMODULE> g_lmdHandles;

#ifdef _WIN64
static const char *kLmdArch = "64";
#else
static const char *kLmdArch = "32";
#endif

enum class LoadResult { NotFound, Loaded, Error };

bool loadLmdLibraries(lumen::LmVm &vm, std::string &err) {
  fs::path libDir = fs::path(lumen::getAppRoot()) / "lib";
  std::error_code ec;
  if (!fs::exists(libDir, ec) || !fs::is_directory(libDir, ec)) {
    return true;
  }

  const std::string archSuffix = kLmdArch;
  std::vector<fs::path> libFiles;
  for (const auto &entry : fs::directory_iterator(libDir, ec)) {
    std::string stem = entry.path().stem().string();
    if (!entry.is_regular_file(ec) || entry.path().extension() != ".lmd") {
      continue;
    }
    if (stem.size() < archSuffix.size() ||
        stem.compare(stem.size() - archSuffix.size(), archSuffix.size(),
                     archSuffix) != 0) {
      continue;
    }
    libFiles.push_back(entry.path());
  }
  std::sort(libFiles.begin(), libFiles.end());

  for (const fs::path &path : libFiles) {
    std::string file = path.string();
    HMODULE handle = LoadLibraryW(path.wstring().c_str());
    if (handle == nullptr) {
      err += "load lmd failed: " + file + "\n";
      return false;
    }

    std::string stem = path.stem().string();
    std::string baseName = stem.substr(0, stem.size() - archSuffix.size());
    std::string entryName = "Lumen_" + baseName;
    auto entry =
        reinterpret_cast<LmdEntry>(GetProcAddress(handle, entryName.c_str()));
    if (entry == nullptr) {
      entryName = "Lumen_" + stem;
      entry =
          reinterpret_cast<LmdEntry>(GetProcAddress(handle, entryName.c_str()));
    }
    if (entry == nullptr) {
      err += "lmd missing export " + entryName + ": " + file + "\n";
      FreeLibrary(handle);
      return false;
    }

    void *rawLibrary = entry(&vm);
    if (rawLibrary == nullptr) {
      err += "lmd entry returned null: " + file + "\n";
      FreeLibrary(handle);
      return false;
    }

    auto *lib = static_cast<lumen::library *>(rawLibrary);
    if (!vm.loadLibrary(*lib)) {
      err += "vm.loadLibrary failed: " + file + "\n";
      FreeLibrary(handle);
      return false;
    }

    g_lmdHandles.push_back(handle);
  }
  return true;
}

LoadResult tryLoadLmdByName(lumen::LmVm &vm, const std::string &name,
                            std::string &err) {
  fs::path candidate =
      fs::path(lumen::getAppRoot()) / "lib" / (name + kLmdArch + ".lmd");
  std::error_code ec;
  if (!fs::exists(candidate, ec)) {
    return LoadResult::NotFound;
  }

  std::string file = candidate.string();
  HMODULE handle = LoadLibraryW(candidate.wstring().c_str());
  if (handle == nullptr) {
    err += "load lmd failed: " + file + "\n";
    return LoadResult::Error;
  }
  std::string entryName = "Lumen_" + name;
  auto entry =
      reinterpret_cast<LmdEntry>(GetProcAddress(handle, entryName.c_str()));
  if (entry == nullptr) {
    err += "lmd missing export " + entryName + ": " + file + "\n";
    FreeLibrary(handle);
    return LoadResult::Error;
  }
  void *raw = entry(&vm);
  if (raw == nullptr) {
    err += "lmd entry returned null: " + file + "\n";
    FreeLibrary(handle);
    return LoadResult::Error;
  }
  auto *lib = static_cast<lumen::library *>(raw);
  if (!vm.loadLibrary(*lib)) {
    err += "vm.loadLibrary failed: " + file + "\n";
    FreeLibrary(handle);
    return LoadResult::Error;
  }
  g_lmdHandles.push_back(handle);

  return LoadResult::Loaded;
}

struct Cli {
  bool compileOnly = false;
  bool hideConsole = false;
  bool packageExec = false;
  bool m32 = false;
  bool m64 = false;
  std::string input;
  std::string output;

  static bool hasFlag(const std::vector<std::string> &args,
                      const std::string &f) {
    return std::find(args.begin(), args.end(), f) != args.end();
  }

  static std::string getParam(const std::vector<std::string> &args,
                              const std::string &f) {
    auto it = std::find(args.begin(), args.end(), f);
    if (it != args.end() && std::next(it) != args.end())
      return *std::next(it);
    return {};
  }

  bool parse(int argc, char **argv) {
    std::vector<std::string> args(argv + 1, argv + argc);

    if (hasFlag(args, "-m32")) {
      m32 = true;
      return true;
    }
    if (hasFlag(args, "-m64")) {
      m64 = true;
      return true;
    }

    compileOnly = hasFlag(args, "-c");
    hideConsole = hasFlag(args, "-mwindow");
    packageExec = hasFlag(args, "-e");

    for (auto &a : args) {
      if (!a.empty() && a[0] != '-') {
        input = a;
        break;
      }
    }

    if (input.empty())
      return false;

    output = getParam(args, "-o");

    if (compileOnly) {
      if (output.empty()) {
        output = fs::path(input).replace_extension(".lvm").string();
      }
    } else if (packageExec) {
      if (output.empty()) {
        output = fs::path(input).replace_extension(".exe").string();
      }
    }

    return true;
  }
};

static std::string stripComments(const std::string &src) {
  std::string out;
  bool lineComment = false;
  bool blockComment = false;
  for (std::size_t i = 0; i < src.size(); ++i) {
    if (lineComment) {
      if (src[i] == '\n') {
        lineComment = false;
        out.push_back(src[i]);
      }
      continue;
    }
    if (blockComment) {
      if (src[i] == '*' && i + 1 < src.size() && src[i + 1] == '/') {
        blockComment = false;
        ++i;
      }
      continue;
    }
    if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '/') {
      lineComment = true;
      ++i;
      continue;
    }
    if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '*') {
      blockComment = true;
      ++i;
      continue;
    }
    out.push_back(src[i]);
  }
  return out;
}

static std::set<std::string> collectImports(const std::string &code) {

  static const std::regex pattern(
      R"(\bimport\s+([A-Za-z_][A-Za-z0-9_]*)|#include\s*[<"]([A-Za-z_][A-Za-z0-9_]*)[>"])");
  std::string clean = stripComments(code);
  std::set<std::string> result;
  auto begin = std::sregex_iterator(clean.begin(), clean.end(), pattern);
  auto end = std::sregex_iterator();
  for (auto it = begin; it != end; ++it) {
    const std::string name = (*it)[1].matched ? (*it)[1].str() : (*it)[2].str();
    if (!name.empty()) {
      result.insert(name);
    }
  }
  return result;
}

bool loadImportsRecursive(lumen::LmVm &vm, const std::string &code,
                          const fs::path &sourceDir,
                          std::set<std::string> &loaded, std::string &err) {
  for (const std::string &name : collectImports(code)) {
    if (loaded.count(name)) {
      continue;
    }
    loaded.insert(name);

    LoadResult lmd = tryLoadLmdByName(vm, name, err);
    if (lmd == LoadResult::Error) {
      return false;
    }
    if (lmd == LoadResult::Loaded) {
      continue;
    }

    std::error_code ec;
    const fs::path builtinModule =
        fs::path(lumen::getAppRoot()) / "lib" / "modules" / (name + ".lum");
    const fs::path localModule = sourceDir / (name + ".lum");
    fs::path moduleFile;
    if (fs::exists(builtinModule, ec)) {
      moduleFile = builtinModule;
    } else if (fs::exists(localModule, ec)) {
      moduleFile = localModule;
    }
    if (moduleFile.empty()) {
      continue;
    }

    const std::string moduleCode =
        lumen::bytesToString(lumen::readFile(moduleFile.string()));

    if (!loadImportsRecursive(vm, moduleCode, moduleFile.parent_path(), loaded,
                              err)) {
      return false;
    }
    if (!vm.loadSource(name, moduleCode, moduleFile.string())) {
      err += "load source failed: " + moduleFile.string() + "\n";
      return false;
    }
  }
  return true;
}

bool loadProgramSources(lumen::LmVm &vm, const std::string &code,
                        const fs::path &sourcePath, std::string &err) {
  std::set<std::string> loaded;
  if (!loadImportsRecursive(vm, code, sourcePath.parent_path(), loaded, err)) {
    return false;
  }
  if (!vm.loadSource("main", code, sourcePath.string())) {
    err += "load source failed: " + sourcePath.string() + "\n";
    return false;
  }
  return true;
}

int compileOnly(const std::string &input, const std::string &output) {
  lumen::LmVm vm;
  std::string err;

  std::string code = lumen::bytesToString(lumen::readFile(input));
  if (!loadProgramSources(vm, code, fs::path(input), err)) {
    std::cerr << err;
    return 1;
  }

  lvm bytecode = vm.compile(err);
  if (bytecode.empty() || !err.empty()) {
    std::cerr << "compile error: " << err << std::endl;
    return 1;
  }

  lumen::writeFile(output, bytecode);
  std::cout << ">> compiled: " << output << std::endl;
  return 0;
}

int runBytecode(const std::string &lvmFile) {
  lumen::LmVm vm;
  std::string err;

  if (!loadLmdLibraries(vm, err)) {
    std::cerr << err;
    return 1;
  }

  std::vector<unsigned char> bytecode = lumen::readFile(lvmFile);
  if (bytecode.empty()) {
    std::cerr << ">> error: empty bytecode" << std::endl;
    return 1;
  }

  vm.loadProgram(bytecode);
  void *result = vm.execute("main", {});
  if (result == nullptr)
    return -1;
  return *(int *)result;
}

int run(const std::string &codeFile) {
  lumen::LmVm vm;
  std::string err;

  std::string code = lumen::bytesToString(lumen::readFile(codeFile));
  if (!loadProgramSources(vm, code, fs::path(codeFile), err)) {
    std::cerr << err;
    return 1;
  }

  lvm bytecode = vm.compile(err);
  if (bytecode.empty() || !err.empty()) {
    std::cerr << "compile error: " << err << std::endl;
    return 1;
  }
  vm.loadProgram(bytecode);

  void *result = vm.execute("main", {});
  if (result == nullptr)
    return -1;
  return *(int *)result;
}

std::vector<unsigned char> getMagicVEC() {
  std::string magic = "$==========@=LVM2>>";
  std::vector<unsigned char> vec;
  vec.resize(magic.size());
  memcpy(vec.data(), magic.data(), magic.size());
  return vec;
}

int packageExec(const std::string &input, const std::string &output,
                bool hideConsole) {
  lumen::LmVm vm;
  std::string err;

  std::string code = lumen::bytesToString(lumen::readFile(input));
  if (!loadProgramSources(vm, code, fs::path(input), err)) {
    std::cerr << err;
    return 1;
  }

  lvm bytecode = vm.compile(err);
  if (bytecode.empty() || !err.empty()) {
    std::cerr << "compile error: " << err << std::endl;
    return 1;
  }
  lvm package;
  if (hideConsole) {
    package = lumen::readFile(lumen::getAppRoot() + "\\wepk.exe");
  } else {
    package = lumen::readFile(lumen::getAppRoot() + "\\cepk.exe");
  }
  lvm magic = getMagicVEC();

  package.insert(package.end(), magic.begin(), magic.end());
  package.insert(package.end(), bytecode.begin(), bytecode.end());

  lumen::writeFile(output, package);
  std::cout << ">> compiled: " << output << std::endl;
  return 0;
}

void hide_console() {
  HWND cw = GetConsoleWindow();
  if (cw == 0) {
    return;
  }
  ShowWindow(cw, 0);
  FreeConsole();
}

int main(int argc, char **argv) {
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);

  Cli cli;
  if (!cli.parse(argc, argv)) {
    std::cout
        << "Lumen Virtual Machine (C) Copyright 2027 RySoftware. version 2.2"
        << std::endl;
    std::cerr << "usage:" << std::endl;
    std::cerr << "  LVM <file.lum>              compile & run" << std::endl;
    std::cerr << "  LVM <file.lvm>              run bytecode" << std::endl;
    std::cerr << "  LVM -c <file.lum> [-o out]  compile only" << std::endl;
    std::cerr << "  LVM -mwindow              hide console" << std::endl;
    std::cerr << "  LVM -e              execute package (.exe)" << std::endl;
    std::cerr << "  LVM -m32 / -m64             arch dispatch" << std::endl;
    return 1;
  }

  if (cli.m32) {
    std::string cmd = "LVM32.exe";
    for (int i = 2; i < argc; ++i) {
      cmd += " \"";
      cmd += argv[i];
      cmd += "\"";
    }
    return system(cmd.c_str());
  }

  if (cli.compileOnly) {
    return compileOnly(cli.input, cli.output);
  }

  if (cli.packageExec) {
    return packageExec(cli.input, cli.output, cli.hideConsole);
  }

  if (cli.hideConsole) {
    hide_console();
  }

  if (!cli.input.empty() && fs::path(cli.input).extension() == ".lvm") {
    return runBytecode(cli.input);
  }

  return run(cli.input);
}