#include "LmTools.hpp"
#include <fstream>
#if defined(_WIN32) || defined(_WIN64)
#include <Windows.h>
#endif

namespace lumen {

#if defined(_WIN32) || defined(_WIN64)
void EnumFilesImpl(const std::wstring &dir, std::vector<std::string> &outList,
                   std::string type) {
  std::wstring search = dir + L"\\*." + StringToWString(type);
  WIN32_FIND_DATAW fd;
  HANDLE hFind = FindFirstFileW(search.c_str(), &fd);
  if (hFind == INVALID_HANDLE_VALUE)
    return;

  do {
    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
      continue;

    std::wstring fullPath = dir + L"\\" + fd.cFileName;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      EnumFilesImpl(fullPath, outList, type);
    } else {
      outList.push_back(WStringToString(fullPath));
    }

  } while (FindNextFileW(hFind, &fd));
  FindClose(hFind);
}

std::vector<std::string> enumRecursiveFiles(std::string Root,
                                            std::string type) {
  std::vector<std::string> fileList;
  std::wstring wRoot = StringToWString(Root);
  EnumFilesImpl(wRoot, fileList, type);
  return fileList;
}

std::string getAppRoot() {
  wchar_t buffer[MAX_PATH] = {0};
  if (!GetModuleFileNameW(NULL, buffer, MAX_PATH))
    return "";

  std::wstring wPath(buffer);
  size_t pos = wPath.find_last_of(L"\\");
  if (pos == std::wstring::npos)
    return "";

  std::wstring wDir = wPath.substr(0, pos);

  int needBytes = WideCharToMultiByte(CP_UTF8, 0, wDir.c_str(), -1, nullptr, 0,
                                      nullptr, nullptr);
  std::string res(needBytes, 0);
  WideCharToMultiByte(CP_UTF8, 0, wDir.c_str(), -1, &res[0], needBytes, nullptr,
                      nullptr);
  res.pop_back();
  return res;
}
#endif

void appendUtf8(std::string &out, unsigned long code) {
  if (code < 0x80) {
    out.push_back(static_cast<char>(code));
  } else if (code < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (code >> 6)));
    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  } else if (code < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (code >> 12)));
    out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (code >> 18)));
    out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  }
}

std::wstring StringToWString(const std::string &text) {
  std::wstring result;
  size_t i = 0;
  while (i < text.size()) {
    unsigned char c = static_cast<unsigned char>(text[i]);
    long long code = 0;
    size_t extra = 0;
    if (c < 0x80) {
      code = c;
      extra = 0;
    } else if ((c & 0xE0) == 0xC0) {
      code = c & 0x1F;
      extra = 1;
    } else if ((c & 0xF0) == 0xE0) {
      code = c & 0x0F;
      extra = 2;
    } else if ((c & 0xF8) == 0xF0) {
      code = c & 0x07;
      extra = 3;
    } else {
      i++;
      continue;
    }
    bool valid = (i + extra < text.size());
    for (size_t k = 1; valid && k <= extra; ++k) {
      unsigned char next = static_cast<unsigned char>(text[i + k]);
      if ((next & 0xC0) != 0x80)
        valid = false;
      else
        code = (code << 6) | (next & 0x3F);
    }
    i += extra + 1;
    if (!valid)
      continue;
#if WCHAR_MAX <= 0xFFFF
    if (code >= 0x10000) {
      long long offset = code - 0x10000;
      result.push_back(static_cast<wchar_t>(0xD800 + (offset >> 10)));
      result.push_back(static_cast<wchar_t>(0xDC00 + (offset & 0x3FF)));
    } else if (code > 0) {
      result.push_back(static_cast<wchar_t>(code));
    }
#else
    if (code > 0) {
      result.push_back(static_cast<wchar_t>(code));
    }
#endif
  }
  return result;
}

std::string WStringToString(const std::wstring &text) {
  std::string result;
  result.reserve(text.size() * 2);
  size_t i = 0;
  while (i < text.size()) {
    unsigned long code = static_cast<unsigned long>(text[i]);
#if WCHAR_MAX <= 0xFFFF
    if (code >= 0xD800 && code <= 0xDBFF && i + 1 < text.size()) {
      unsigned long low = static_cast<unsigned long>(text[i + 1]);
      if (low >= 0xDC00 && low <= 0xDFFF) {
        code = 0x10000UL + ((code - 0xD800UL) << 10) + (low - 0xDC00UL);
        i++;
      }
    }
#endif
    appendUtf8(result, code);
    i++;
  }
  return result;
}

std::vector<unsigned char> readFile(std::string filename) {
  std::vector<unsigned char> result;
  std::ifstream file(filename.c_str(), std::ios::binary);
  if (!file.is_open()) {
    return result;
  }
  file.seekg(0, std::ios::end);
  std::streamsize size = file.tellg();
  file.seekg(0, std::ios::beg);
  result.resize(static_cast<size_t>(size));
  if (file.read(reinterpret_cast<char *>(result.data()), size)) {
    return result;
  } else {
    result.clear();
    return result;
  }
}
bool writeFile(std::string filename, const std::vector<unsigned char> &data) {
  std::ofstream file(filename.c_str(), std::ios::binary);
  if (!file.is_open()) {
    return false;
  }
  file.write(reinterpret_cast<const char *>(data.data()),
             static_cast<std::streamsize>(data.size()));
  if (!file.good()) {
    return false;
  }
  file.close();
  return true;
}

std::string bytesToString(const std::vector<unsigned char> &bs) {
  auto null_iter = std::find(bs.begin(), bs.end(), 0);
  return std::string(bs.begin(), null_iter);
}

std::vector<unsigned char> stringToBytes(const std::string &str) {
  std::vector<unsigned char> RET;
  if (str.empty()) {
    return RET;
  }
  RET.reserve(str.size());
  for (char c : str) {
    RET.push_back(static_cast<unsigned char>(c));
  }
  return RET;
}

std::string getFileName(const std::string &filename) {
  size_t slash = filename.find_last_of("\\/");
  size_t dot = filename.find_last_of(".");
  return filename.substr(slash + 1, dot - slash - 1);
}
} // namespace lumen