#ifndef LM_API_H
#define LM_API_H

/*
    Lumen ᠯᠦᠮᠡᠨ Program Language
    Copyright RySoftware·Hohhot

    QQ-Group: 2160084922
    Email: 778251603@qq.com
    GitHub: https://github.com/qq778251603/LumenJIT
*/

#ifdef __cplusplus
#if defined(_WIN32) &&                                                         \
    (defined(_WINDLL) || defined(__DLL__) || defined(SHARED_API))
#define LAPI extern "C"
#define LMEXP extern "C" __declspec(dllexport)
#else
#define LAPI extern "C"
#define LMEXP extern "C"
#endif
#else
#if defined(_WIN32) &&                                                         \
    (defined(_WINDLL) || defined(__DLL__) || defined(SHARED_API))
#define LAPI
#define LMEXP __declspec(dllexport)
#else
#define LAPI
#define LMEXP
#endif
#endif

#define LMABI_FUNC void *LVM, int argc, void **argv, char **argTypes
#define LMABI_SFUNC                                                            \
  void *LVM, void *self, int argc, void **argv, char **argTypes

#include "LmLexer.hpp"
#include "LmParser.hpp"
#include "LmTools.hpp"
#include "LmVm.hpp"

#endif
