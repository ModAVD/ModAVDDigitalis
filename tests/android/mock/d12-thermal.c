// SPDX-License-Identifier: Apache-2.0
// An ordinary freestanding ARM64 callback, assembled once by the pinned CI
// compiler. It only records the incoming arguments in the caller's own cookie.
typedef unsigned long long U64;
typedef unsigned int U32;
struct Row { U64 arg[8]; U64 calls, result, identity; };
void d12_thermal(struct Row* out,float current,float forecast,int seconds,
                 const void* thresholds,U64 count) {
  union { float f; U32 u; } a={current}, b={forecast};
  out->arg[0]=(U64)out; out->arg[1]=a.u; out->arg[2]=b.u;
  out->arg[3]=(U64)(long long)seconds; out->arg[4]=(U64)thresholds; out->arg[5]=count;
  out->calls++; out->identity=0x5d12;
}
