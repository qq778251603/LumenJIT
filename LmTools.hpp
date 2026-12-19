#ifndef LM_TOOLS_HPP
#define LM_TOOLS_HPP
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lumen {
std::wstring StringToWString(const std::string &text);
std::string WStringToString(const std::wstring &text);

#if defined(_WIN32) || defined(_WIN64)
std::vector<std::string> enumRecursiveFiles(std::string Root,
                                            std::string type = "*");
std::string getAppRoot();
#endif

std::vector<unsigned char> readFile(std::string filename);
bool writeFile(std::string filename, const std::vector<unsigned char> &data);
std::string bytesToString(const std::vector<unsigned char> &bs);
std::vector<unsigned char> stringToBytes(const std::string &str);
std::string getFileName(const std::string &filename);
} // namespace lumen

namespace lumen {
struct funcInfo {
  std::string name;
  std::string reType;
  std::vector<std::string> argTypes;
  std::vector<std::string> paramNames;
  std::string doc;
  std::uint8_t callConv = 0;
  std::vector<std::int64_t> paramDefaults;

  void *fnAddr;

  std::string symbolName;
};

struct dataInfo {
  std::string name;
  std::string type;
  void *value;
  std::string doc;
};

struct fnStuctInfo {
  std::string name;
  std::string doc;
  funcInfo ctor;
  funcInfo dtor;
  std::vector<funcInfo> fnList;
  std::vector<dataInfo> dataList;
};

struct structInfo {
  std::string name;
  std::string doc;
  std::vector<dataInfo> dataList;
};

struct library {

  std::string name;

  float version;

  std::string doc;

  std::vector<funcInfo> functions;

  std::vector<dataInfo> datas;

  std::vector<fnStuctInfo> fnStructs;

  std::vector<structInfo> structs;
};

void *invokName(void *LVM, std::string fnName, std::vector<void *> args);

void *invokAddr(void *fnAddr, std::vector<void *> args,
                const std::vector<std::string> &argTypes = {},
                const std::string &retType = "int", bool stdcall = false);

struct moduleFieldInfo {
  std::string name;
  std::string type;
  std::uint32_t offset = 0;
};

struct moduleStructInfo {
  std::string name;
  std::string baseName;
  std::vector<moduleFieldInfo> fields;
  std::vector<funcInfo> methods;
  funcInfo ctor;
  funcInfo dtor;

  std::vector<funcInfo> ctors;
  std::vector<funcInfo> operators;
  std::uint32_t size = 0;
  bool isClass = false;

  std::vector<std::pair<std::string, std::int32_t>> virtualSlots;
};

struct moduleAliasInfo {
  std::string name;
  std::string type;
};

struct moduleInfo {
  std::string name;
  std::vector<funcInfo> functions;
  std::vector<dataInfo> datas;
  std::vector<moduleStructInfo> structs;
  std::vector<moduleAliasInfo> aliases;
  std::vector<std::string> readOnlyDatas;

  std::unordered_map<std::string, std::string> macros;
  bool isLibrary = false;
};
} // namespace lumen
#endif
