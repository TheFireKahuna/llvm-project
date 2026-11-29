// On Windows Itanium and NT-POSIX a function or variable that is declared
// dllexport is this image's, so it is protected: its image binds it, and its
// symbol tells the linker so. A weak declaration, which may be null, is not.
// Other Windows targets are unchanged.

// RUN: %clang_cc1 -triple x86_64-unknown-windows-itanium -fdeclspec \
// RUN:   -fno-function-type-prefix -emit-llvm -o - %s | FileCheck %s
// RUN: %clang_cc1 -triple aarch64-pc-windows-ntposix -fdeclspec \
// RUN:   -fno-function-type-prefix -emit-llvm -o - %s | FileCheck %s
// RUN: %clang_cc1 -triple x86_64-w64-windows-gnu -fdeclspec -emit-llvm -o - %s \
// RUN:   | FileCheck %s --check-prefix=OTHER --implicit-check-not=protected
// RUN: %clang_cc1 -triple i686-unknown-windows-itanium -fdeclspec -emit-llvm \
// RUN:   -o - %s | FileCheck %s --check-prefix=OTHER --implicit-check-not=protected

__declspec(dllexport) int var = 1;
__declspec(dllexport) extern int declared_var;
__declspec(dllexport) void fn(void) {}
__declspec(dllexport) void declared(void);
__declspec(dllexport) __attribute__((weak)) void weak_fn(void) {}
__declspec(dllexport) __attribute__((weak)) void weak_declared(void);

int use(void) {
  declared();
  if (weak_declared)
    weak_declared();
  return declared_var;
}

// CHECK-DAG: @var = protected dllexport global i32 1
// CHECK-DAG: @declared_var = external protected global i32
// CHECK-DAG: define protected dllexport void @fn()
// CHECK-DAG: declare protected void @declared()
// CHECK-DAG: define weak protected dllexport void @weak_fn()
// CHECK-DAG: declare extern_weak void @weak_declared()

// OTHER-DAG: @var = dso_local dllexport global i32 1
// OTHER-DAG: define dso_local dllexport void @{{_?}}fn()
