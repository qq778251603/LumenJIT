<div align="center">

<img src="LumenIco.png" alt="Lumen" width="180"/>

# Lumen Programming Language

**A statically typed, C++-style language with a JIT engine and real C/C++ memory layout.**

`char` is `char`, `string` matches `std::string`, `vector<T>` matches `std::vector<T>`,
and every object follows C++ ABI rules — so Lumen talks to native code without glue layers.

[Features](#features) · [Quick Start](#quick-start) · [Embedding](#embedding-in-your-c-app) · [Build](#building-from-source) · [Language Tour](#language-tour) · [Documentation](#documentation)

![License](https://img.shields.io/badge/license-MIT-blue)
![Platform](https://img.shields.io/badge/platform-Windows%20x64%20%7C%20x86-lightgrey)
![Standard](https://img.shields.io/badge/C%2B%2B-20-00599C)

</div>

---

## Features

- **C++-style syntax** — `if` / `while` / `for` / `switch` / `struct` / `class` / `enum class`, so C++ developers are productive immediately.
- **Real C/C++ memory layout** — primitive widths match the host ABI, `"..."` literals are true `char*`, `L"..."` are true `wchar_t*`, and `struct`/`class` objects use C++ layout with a real vtable.
- **STL parity** — `string`, `wstring` and `vector<T>` mirror `std::string`, `std::wstring` and `std::vector<T>`, including `substr`, `find`, `push_back`, `insert`, `erase`, `reserve` and friends.
- **Full OOP** — access control, constructor overloading and chaining, destructors, operator overloading, `const` member functions, `virtual` / `override` polymorphism through real vtables.
- **Dual execution engines** — a bytecode interpreter and a hot-spot JIT compiler that are semantically identical; the JIT covers every opcode with automatic fallback, so behavior never diverges.
- **Macro system** — `#define` object-like and function-like macros expanded before lexing, with `#undef` and bounded nested expansion.
- **Modules** — import(or #include) source modules (`.lum`) or native extension libraries (`.lmd`) with OOP types crossing module boundaries.
- **First-class native interop** — call Win32 and any C DLL directly, take function addresses (`&func`) that produce real C ABI trampolines, and pass `__stdcall` or `cdecl` as needed.
- **Embeddable** — one static library (`LmApi.h` + `lumen.lib`) plugs the whole language into a host C++ application.
- **Tooling** — VSCode extension with syntax highlighting, LSP completions and hover docs, plus a header converter (`h2lum`) that turns C headers into Lumen modules.

## Quick Start

Run a script (JIT enabled by default):

```powershell
LVM.exe hello.lum
```

A complete Lumen program:

```cpp
int main() {
    println("Hello, Lumen!");
    return 0;
}
```

Compile to bytecode and run it separately:

```powershell
LVM.exe -c hello.lum -o hello.lvm
LVM.exe hello.lvm
```

Set `LVM_NO_JIT=1` to force interpreter mode and compare results with the JIT.

## Native Interop in Both Directions

Lumen scripts can call C++ functions, and C++ hosts can drive Lumen scripts.
Below is the complete interop demo from [`examples/interop`](examples/interop).

**`t.lum`** — declares native function slots and calls them:

```cpp
using add = int (pAdd = null) (int a, int b);
using sub = int (pSub = null) (int a, int b);

void setFuncPtr(vector<void*> funcs){
    pAdd = funcs[0];
    pSub = funcs[1];
}

void run(){
    int a = 123;
    int b = 456;
    println(add(a, b));
}
```

**`t.cpp`** — the host registers real C++ functions and runs the script:

```cpp
#include <iostream>
#include <LmApi.h>

int add(int a, int b){
    return a + b;
}

int sub(int a, int b){
    return a - b;
}

int main(){
    lumen::LmVm vm; std::string error;
    vm.loadMain(vm.compile(lumen::bytesToString(lumen::readFile("t.lum")), error));
    std::vector<void*> funcs = {&add, &sub};
    vm.execute("setFuncPtr", {&funcs});
    vm.execute("run", {});
    return 0;
}
```

Output:

```
579
```

Scripts can also call system DLLs directly:

```cpp
void* h = LoadLibrary("user32.dll");
void* msg = GetProcAddress(h, "MessageBoxA");
using MessageBox = __stdcall int (void*, string, string, int) (p = msg);
MessageBox(null, "Hello", "Lumen", 0);
FreeLibrary(h);
```

## Embedding in Your C++ App

Include `LmApi.h`, link the `lumen` static library, and the whole language is yours:

```cpp
#include "LmApi.h"

int main() {
    lumen::LmVm vm;
    std::string err;
    auto program = vm.compile("int main() { println(\"Hi\"); return 0; }", err);
    vm.loadMain(program);
    vm.execute("main", {});
    return 0;
}
```

Register C++ functions, data, structs and structs-with-methods for the script to `import`:

```cpp
lumen::library lib;
lib.name = "host";
lib.functions.push_back({"SumChars", "int", {"char", "char"}, &fn_SumChars, "sum of two chars"});
vm.loadLibrary(lib);
```

Complete, runnable samples live in [`lib/Lmd_And_SLib_Demo`](lib/Lmd_And_SLib_Demo):

- **HostStlDemo** — minimal embedding: register a host library, run a script that uses STL types, OOP, macros and host calls.
- **LumenLibrary_Demo** — every `lumen::library` capability: functions, read-only data, arrays, structs, structs with methods, host-to-script callbacks, and a native `.lmd` extension build.

## Building from Source

Requirements: Windows 10+, CMake 3.20+, and one of MSVC / clang-cl / clang++.

```powershell
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
```

Or with Visual Studio / any generator you prefer. Build options:

| Option | Default | Description |
|--------|---------|-------------|
| `LUMEN_BUILD_EXAMPLES` | `ON` | Host embedding demos and interop sample |
| `LUMEN_BUILD_TOOLS` | `ON` | `h2lum`, `lumen_check`, `lmd_inspect` |

Targets produced:

| Target | Description |
|--------|-------------|
| `lumen` | The language engine as a static library (lexer, parser, VM, JIT, builtins, vendored AsmJit) |
| `HostStlDemo` | Minimal host embedding demo |
| `LumenLibraryDemo` | Full external-library demo |
| `LumenDemoLmd` | The same demo built as a native `.lmd` extension |
| `InteropDemo` | The `t.lum` / `t.cpp` interop sample |
| `h2lum` | C header (.h) to Lumen module (.lum) converter |
| `lumen_check` / `lmd_inspect` | Language-service inspection tools |

`cmake --install` deploys the SDK into `install/x64/` or `install/x86/`, each with `include/` and `lib/` subdirectories.

## Language Tour

### Types with real C widths

| Type | Width | Type | Width |
|------|-------|------|-------|
| `bool`, `char`, `byte`, `ubyte` | 1 | `long`, `ulong`, `longlong`, `ulonglong`, `double` | 8 |
| `wchar_t`, `short`, `ushort` | 2 | `float` | 4 |
| `int`, `uint` | 4 | `char*`, `wchar_t*`, `T*` | pointer |

`string` ≈ `std::string`, `wstring` ≈ `std::wstring`, `vector<T>` ≈ `std::vector<T>`, `T[N]` is a C static array. Arithmetic follows C++ usual arithmetic conversions.

### OOP with real vtables

```cpp
struct Shape {
    int kind = 1;
    virtual int area() { return this->kind; }
};
struct Square : Shape {
    int side = 5;
    int area() override { return this->side * this->side; }
};

int main() {
    Shape* s = new Square();
    println(s->area());   // 25 — dispatched to Square::area at runtime
    return 0;
}
```

Constructor overloading, constructor/destructor chaining, operator overloading, `const` member functions and virtual destructors all follow C++ semantics.

### Modules

```cpp
import math_util;
from math_util import add;

int main() {
    println(math_util::add(2, 3));
    println(add(4, 5));
    return 0;
}
```

Module resolution order: native `<root>/lib/<name><64|32>.lmd`, then `<root>/lib/modules/<name>.lum`, then a sibling `<name>.lum`. Bundled modules include `windows`, `file` and `sqlite3` bindings.

### Macros expanded before lexing

```cpp
#define MAX(a, b) ((a) > (b) ? (a) : (b))

int main() {
    println(MAX(3, 7));   // 7
    return 0;
}
```

### Batteries included

`#define`/`#undef` macros, `enum`/`enum class`, `typedef`, pointers with element-scaled arithmetic, references, range-`for`, `switch` without fall-through, `LoadLibrary`/`GetProcAddress`, the full math suite, and more — see the [guide](Lumen_Beginner_Guide.md) for the complete tour.

## Examples

Runnable scripts in [`examples`](examples):

- [`gomoku.lum`](examples/gomoku.lum) — Gomoku game with a Win32 GUI
- [`snake_win32.lum`](examples/snake_win32.lum) — Snake using the Windows API
- [`window.lum`](examples/window.lum) / [`wndproc.lum`](examples/wndproc.lum) — window creation and message handling
- [`SqliteDemo.lum`](examples/SqliteDemo.lum) — SQLite through the bundled `sqlite3` module

## IDE Support

The [`lumen-vscode`](lumen-vscode) directory contains the complete VSCode extension: grammar, LSP server, snippets, debugger configuration and examples. It provides syntax highlighting for the whole type system, completion with builtin documentation, and one-click run.

## Documentation

The full language handbook — types, operators, control flow, OOP rules, modules, builtin reference, native interop and the `.lmd` extension format — is in **[Lumen_Beginner_Guide.md](Lumen_Beginner_Guide.md)**.

## Community

Questions and suggestions: QQ group 2160084922, or search for Lumen编程语言.

## License

[MIT](LICENSE) © RySoftware (Hohhot Bayannur)
