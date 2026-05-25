// RUN: %clang_cc1 %s -std=c++17 -gcodeview -debug-info-kind=limited \
// RUN:     -triple x86_64-windows-msvc -fno-use-cxa-atexit -disable-O0-optnone \
// RUN:     -emit-llvm -o - | FileCheck %s

// The names of CodeView dynamic initializers and atexit destructors should
// match the ones MSVC emits: namespace-scope variables get their namespace in
// front, static data members are fully qualified inside the quotes.

struct A {
  A(int);
  ~A();
};

A glob(1);
// CHECK-DAG: name: "`dynamic initializer for 'glob'"
// CHECK-DAG: name: "`dynamic atexit destructor for 'glob'"

namespace ns {
A nsglob(2);
// CHECK-DAG: name: "ns::`dynamic initializer for 'nsglob'"
// CHECK-DAG: name: "ns::`dynamic atexit destructor for 'nsglob'"
namespace inner {
A deep(3);
// CHECK-DAG: name: "ns::inner::`dynamic initializer for 'deep'"
} // namespace inner
} // namespace ns

struct Plain {
  static A sdm;
  struct Nested {
    static A sdm2;
  };
};
A Plain::sdm(4);
A Plain::Nested::sdm2(5);
// CHECK-DAG: name: "`dynamic initializer for 'Plain::sdm'"
// CHECK-DAG: name: "`dynamic atexit destructor for 'Plain::sdm'"
// CHECK-DAG: name: "`dynamic initializer for 'Plain::Nested::sdm2'"

namespace ns {
struct InNs {
  static A sdm;
};
A InNs::sdm(6);
// CHECK-DAG: name: "`dynamic initializer for 'ns::InNs::sdm'"

template <typename T> struct TplInNs {
  static A sdm;
};
template <typename T> A TplInNs<T>::sdm(7);
template struct TplInNs<int>;
// CHECK-DAG: name: "`dynamic initializer for 'ns::TplInNs<int>::sdm'"
} // namespace ns

template <typename T> struct Outer {
  template <typename U> struct In {
    static A sdm;
  };
};
template <typename T> template <typename U> A Outer<T>::In<U>::sdm(8);
template struct Outer<int>::In<char>;
// CHECK-DAG: name: "`dynamic initializer for 'Outer<int>::In<char>::sdm'"

template <typename T> struct FooTpl {
  template <typename U> static A sdm_tpl;
};
template <typename T> template <typename U> A FooTpl<T>::sdm_tpl(9);
template A FooTpl<int>::sdm_tpl<int>;
// CHECK-DAG: name: "FooTpl<int>::`dynamic initializer for 'FooTpl<int>::sdm_tpl<int>'"

// A function-local class used as a template argument is qualified with its
// enclosing method. MSVC spells this one as
// `dynamic initializer for 'N::Reg<N::T0 const ,`N::Foo::bar'::`2'::L,3>::Id',
// but prints cv-qualifiers and local-class discriminators differently.
namespace N {
volatile unsigned g_mixer = 1;
template <typename T, typename Tag, unsigned Salt> struct Reg {
  static const unsigned short Id;
};
template <typename T, typename Tag, unsigned Salt>
const unsigned short Reg<T, Tag, Salt>::Id =
    static_cast<unsigned short>((g_mixer ^ (Salt * 17u)) & 0xffffu);
struct T0 {};
struct Foo {
  void bar(float) {
    struct L {};
    volatile unsigned short x = Reg<T0 const, L, 3u>::Id;
    (void)x;
  }
};
void useit() {
  Foo f;
  f.bar(0.f);
}
} // namespace N
// CHECK-DAG: name: "`dynamic initializer for 'N::Reg<const N::T0,`N::Foo::bar'::`{{[0-9]+}}'::L,3>::Id'"
