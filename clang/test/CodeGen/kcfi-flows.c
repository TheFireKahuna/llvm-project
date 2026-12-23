// RUN: %clang_cc1 -triple x86_64-pc-windows-ntposix -fsanitize=kcfi \
// RUN:   -fsanitize-cfi-icall-generalize-pointers -emit-llvm -o - %s \
// RUN:   | FileCheck %s --implicit-check-not=__kcfi_typeid_
// RUN: %clang_cc1 -triple aarch64-unknown-windows-itanium -fsanitize=kcfi \
// RUN:   -emit-llvm -o - %s \
// RUN:   | FileCheck %s --implicit-check-not=__kcfi_typeid_
// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -fsanitize=kcfi \
// RUN:   -emit-llvm -o - %s | FileCheck %s --check-prefix=ELF

/// A unit states which KCFI types code without a type prefix of ours may
/// reach, so that the link opens them: those it opens itself, each by its
/// precise key and type ID; those a declaration or a definition hands over,
/// on the name, which the link opens once the name proves to be such code
/// or such code names it; and those a call through a type hands back. The
/// object states the type of an address-taken declaration itself, in place
/// of the __kcfi_typeid_ constant, which the link defines. Each source below
/// opens a type of its own.

typedef int (*fn_cast)(char);
typedef int (*fn_vaarg)(short);
typedef int (*fn_union)(long);
typedef int (*fn_import)(float);
typedef int (*fn_export)(double);
typedef int (*fn_extern)(long long);
typedef int (*fn_param)(unsigned);
typedef int (*fn_result)(unsigned char);
typedef int (*fn_alloc)(unsigned short);
typedef fn_result (*fn_getter)(void);

__attribute__((dllimport)) fn_import imp_get(void);
fn_extern ext_get(void);
int ext_taken(int);
struct alloc { fn_alloc f; };
void *malloc(unsigned long long) __attribute__((malloc, alloc_size(1)));

union u { fn_union f; void *p; };
fn_getter getter;
int (*taken)(int) = ext_taken;

// A cast, a va_arg read and a union read open their types.
int cast(void *p) { return ((fn_cast)p)('a'); }
int vaarg(int n, ...) {
  __builtin_va_list ap;
  __builtin_va_start(ap, n);
  fn_vaarg f = __builtin_va_arg(ap, fn_vaarg);
  __builtin_va_end(ap);
  return f(1);
}
int unionread(union u *x) { return x->f(1); }

// A known import's result opens its type; another C declaration states it.
int imports(void) { return imp_get()(1.0f) + ext_get()(1); }

// An export opens the function pointers it is handed; another C definition
// states them.
__attribute__((dllexport)) void exp_reg(fn_export f) {}
void c_reg(fn_param f) {}

// A call through a type hands back what its result holds.
int calls(void) { return getter()(1); }

// What an allocation returns is no value another image handed over.
int allocs(void) { return ((struct alloc *)malloc(8))->f(1); }

// A C declaration that is handed an object untyped may fill it; a record
// that what one returns is converted to a pointer to holds what it wrote, also
// where a local holds the value first.
typedef int (*fn_filled)(signed char);
typedef int (*fn_record)(_Bool);
typedef int (*fn_local)(float, float);
struct filled { fn_filled f; };
struct record { fn_record f; };
struct local { fn_local f; };
void ext_fill(void *out);
void *ext_record(void);
void *ext_local(void);
int untyped(void) {
  struct filled x;
  ext_fill(&x);
  return x.f(1);
}
int records(void) { return ((struct record *)ext_record())->f(1); }
int locals(void) {
  void *v = ext_local();
  return ((struct local *)v)->f(1, 2);
}

// CHECK:     declare {{.*}}ptr @imp_get()
// CHECK-NOT: !kcfi_flow
// CHECK:     declare {{.*}}ptr @ext_get(){{.*}} !kcfi_flow ![[EXTERN:[0-9]+]]
// CHECK:     define {{.*}}void @c_reg(ptr noundef %f){{.*}} !kcfi_flow ![[PARAM:[0-9]+]]
// CHECK:     declare {{.*}}ptr @malloc(i64 noundef){{( #[0-9]+)?$}}
// CHECK:     declare {{.*}}void @ext_fill(ptr noundef){{.*}} !kcfi_flow ![[#]]
// CHECK:     declare {{.*}}ptr @ext_record(){{.*}} !kcfi_flow ![[#]]
// CHECK:     declare {{.*}}ptr @ext_local(){{.*}} !kcfi_flow ![[#]]

/// Opened: the cast, va_arg and union types, the import's result and the
/// export's parameter.
// CHECK:     !kcfi.open = !{![[#]], ![[#]], ![[#]], ![[#]], ![[#]]}
// CHECK:     !kcfi.flows = !{![[#]]}

// CHECK:     ![[EXTERN]] = !{i64 {{-?[0-9]+}}, i64 {{[0-9]+}}}
// CHECK:     ![[PARAM]] = !{i64 {{-?[0-9]+}}, i64 {{[0-9]+}}}

// ELF-NOT: !kcfi.open
// ELF-NOT: !kcfi.flows
// ELF-NOT: !kcfi_flow
