#ifndef LM_VM_HPP
#define LM_VM_HPP

#include "LmTools.hpp"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#define lvm std::vector<unsigned char>

namespace lumen {
  
// Arrays are uniformly represented as std::vector<T>* at the host ABI layer:
//   int[]    -> std::vector<int>*
//   string[] -> std::vector<const char*>*
//   byte[]   -> std::vector<std::uint8_t>*
// The VM internally marshals script arrays into std::vector with the
// corresponding element width. The caller can reinterpret argv[i] according
// to the declared array type. When returning an array, simply return a
// std::vector<T>* as well.
// Both fixed-length arrays (e.g. int[N]) and dynamic arrays (e.g. int[])
// are represented as std::vector<T>* at the ABI layer.
class LmVm {
public:
  LmVm();
  ~LmVm();

public:
  void *execute(std::string fnName, std::vector<void *> args,
                std::string reType = "");

  bool loadSource(const std::string &name, const std::string &source,
                  const std::string &path = std::string());

  lvm compile(std::string &error, const std::vector<std::string> &defines = {});

  bool loadProgram(lvm programByteCode);

  bool loadProgramFile(const std::string &path) {
    return loadProgram(lumen::readFile(path));
  }
  static bool saveBytecodeFile(const std::string &path, const lvm &byteCode) {
    return lumen::writeFile(path, byteCode);
  }

  bool loadLibrary(library libstruct);

  bool hasFunction(const std::string &fnName);

  std::string getByteCodeText(lvm byteCode);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  friend void *lumen::invokName(void *, std::string, std::vector<void *>);
  friend void *lumen::invokAddr(void *, std::vector<void *>,
                                const std::vector<std::string> &,
                                const std::string &, bool);
  void *invokCallback(std::string fnName, void *fnAddr,
                      std::vector<void *> args);
};
} // namespace lumen

#endif
