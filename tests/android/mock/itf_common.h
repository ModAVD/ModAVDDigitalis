// SPDX-License-Identifier: Apache-2.0
// Interface tables of a fake host library, called by ARM64 code.
//
// Guest code calls the create function, asks the object for an interface and
// then calls each method through the table it was given, as an app does. The
// types of a method come from the public headers at compile time. Every pointer
// refers to memory of this test. No device, service or playback is involved.
#pragma once

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "gtest/gtest.h"

#include "berberis/base/logging.h"
#include "berberis/guest_abi/function_wrappers.h"
#include "berberis/guest_abi/guest_params.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/proxy_loader/proxy_library_builder.h"
#include "berberis/runtime_primitives/host_function_wrapper_impl.h"
#include "berberis/test_utils/guest_exec_region.h"
#include "berberis/test_utils/translation_test.h"

namespace berberis {
namespace {

using ItfWords = std::vector<uint64_t>;

constexpr size_t kItfArgs = 16;
constexpr size_t kItfBlob = 256;
constexpr size_t kItfGuard = 16;

// One memory block for each argument. The bytes around it must stay as they are.
struct ItfBuffer {
  alignas(16) uint8_t before[kItfGuard];
  uint8_t data[kItfBlob];
  uint8_t after[kItfGuard];
};
ItfBuffer itf_buffers[kItfArgs];
constexpr uint8_t kItfGuardByte = 0xc3;

// What the host function saw.
struct ItfObserved {
  uint64_t calls = 0;
  uint64_t id = 0;
  ItfWords args;
  ItfWords inputs;
};
ItfObserved itf_observed;
int itf_vector;

// A changed input for the negative controls, from the environment. The expected
// values are complete before it is applied.
struct ItfControl {
  std::string kind;
  uint64_t first = 0;
  uint64_t second = 0;
};

const ItfControl& ItfGetControl() {
  static const ItfControl control = [] {
    ItfControl result;
    const char* text = std::getenv("DIGITALIS_ITF_CONTROL");
    if (text != nullptr) {
      char kind[16] = {};
      if (std::sscanf(text, "%15[a-z],%" SCNx64 ",%" SCNx64, kind, &result.first, &result.second) == 3) {
        result.kind = kind;
      } else {
        ADD_FAILURE() << "Malformed DIGITALIS_ITF_CONTROL";
      }
    }
    return result;
  }();
  return control;
}

template <typename T>
uint64_t ItfWord(T value) {
  if constexpr (std::is_pointer_v<T>) {
    return reinterpret_cast<uintptr_t>(value);
  } else if constexpr (std::is_signed_v<T>) {
    return static_cast<uint64_t>(static_cast<int64_t>(value));
  } else {
    return static_cast<uint64_t>(value);
  }
}

// Every byte differs, and the top byte names the argument. The top bit is set
// in vector 0, so a signed value is negative there, and clear in vector 1.
template <typename T>
T ItfPlanned(size_t slot) {
  static_assert(std::is_integral_v<T>);
  uint64_t bits = 0;
  for (size_t i = 0; i < sizeof(T); ++i) {
    bits = (bits << 8) | (((itf_vector == 0 ? 0x91u : 0x21u) + slot + 0x13u * i) & 0xffu);
  }
  return static_cast<T>(bits);
}

// The register or the stack slot that carries the value. AAPCS64 leaves the
// bits above a narrow argument undefined. They are the opposite of the sign
// here: a value that is not cut to its type, or not extended again, is wrong.
template <typename T>
uint64_t ItfRegister(T value) {
  uint64_t raw = static_cast<uint64_t>(static_cast<std::make_unsigned_t<T>>(value));
  if constexpr (sizeof(T) < sizeof(uint64_t)) {
    if (itf_vector != 0) {
      raw |= ~uint64_t{0} << (8 * sizeof(T));
    }
  }
  return raw;
}

// The two patterns differ in the top bit of every byte.
uint8_t ItfInputByte(size_t slot, size_t offset) {
  return static_cast<uint8_t>((slot * 0x1du + offset * 7u + static_cast<size_t>(itf_vector) * 0x35u) & 0x7fu);
}

uint8_t ItfOutputByte(size_t slot, size_t offset) {
  return static_cast<uint8_t>((slot * 0x17u + offset * 11u + static_cast<size_t>(itf_vector) * 0x29u) | 0x80u);
}

void ItfAppendBytes(ItfWords* words, const uint8_t* bytes, size_t size) {
  for (size_t i = 0; i < size; i += sizeof(uint64_t)) {
    uint64_t word = 0;
    std::memcpy(&word, bytes + i, std::min(sizeof(word), size - i));
    words->push_back(word);
  }
}

void ItfAppend(ItfWords* words, const ItfWords& more) {
  words->insert(words->end(), more.begin(), more.end());
}

// The host reads the block behind every pointer, and more than one element of a
// short type because most of these are arrays.
template <typename P>
constexpr size_t ItfInputBytes() {
  if constexpr (std::is_void_v<P>) {
    return 16;
  } else {
    static_assert(sizeof(P) <= kItfBlob);
    return (std::max<size_t>(sizeof(P), 16) + 7) & ~size_t{7};
  }
}

// It writes exactly one object of the type.
template <typename P>
constexpr size_t ItfOutputBytes() {
  if constexpr (std::is_void_v<P>) {
    return 16;
  } else {
    static_assert(sizeof(P) <= kItfBlob);
    return sizeof(P);
  }
}

void ItfReset(int vector) {
  itf_vector = vector;
  itf_observed = {};
  for (size_t slot = 0; slot < kItfArgs; ++slot) {
    ItfBuffer& buffer = itf_buffers[slot];
    std::memset(buffer.before, kItfGuardByte, sizeof(buffer.before));
    std::memset(buffer.after, kItfGuardByte, sizeof(buffer.after));
    for (size_t i = 0; i < kItfBlob; ++i) {
      buffer.data[i] = ItfInputByte(slot, i);
    }
  }
}

uint64_t ItfDamagedGuards() {
  uint64_t damaged = 0;
  for (const ItfBuffer& buffer : itf_buffers) {
    for (size_t i = 0; i < kItfGuard; ++i) {
      damaged += buffer.before[i] != kItfGuardByte || buffer.after[i] != kItfGuardByte;
    }
  }
  return damaged;
}

// What the ARM64 code below loads and stores.
struct ItfCall {
  uint64_t args[kItfArgs];
  uint64_t target;
  uint64_t result;
};
static_assert(offsetof(ItfCall, target) == 128);
static_assert(offsetof(ItfCall, result) == 136);

// Registers and stack slots without an argument hold something as well.
ItfCall ItfNewCall() {
  ItfCall call;
  for (size_t i = 0; i < kItfArgs; ++i) {
    call.args[i] = 0x5a5a00005a5a0000u + i;
  }
  call.target = 0;
  call.result = 0x5a5a5a5a5a5a5a5au;
  return call;
}

// Loads x0-x7 and eight stack slots and calls either a method, whose byte
// offset in the table of the interface in x0 is given, or a function address.
template <bool kMethod>
void ItfInvoke(ItfCall* call) {
  using Entry = void (*)(ItfCall*);
  static const Entry entry = [] {
    const uint32_t code[] = {
        0xa9be7bfd,                         // stp x29, x30, [sp, #-32]!
        0xf9000bf3,                         // str x19, [sp, #16]
        0x910003fd,                         // mov x29, sp
        0xaa0003f3,                         // mov x19, x0
        0xd10103ff,                         // sub sp, sp, #64
        0xa9442a69,                         // ldp x9, x10, [x19, #64]
        0xa9002be9,                         // stp x9, x10, [sp]
        0xa9452a69,                         // ldp x9, x10, [x19, #80]
        0xa9012be9,                         // stp x9, x10, [sp, #16]
        0xa9462a69,                         // ldp x9, x10, [x19, #96]
        0xa9022be9,                         // stp x9, x10, [sp, #32]
        0xa9472a69,                         // ldp x9, x10, [x19, #112]
        0xa9032be9,                         // stp x9, x10, [sp, #48]
        0xf9404269,                         // ldr x9, [x19, #128]
        0xa9400660,                         // ldp x0, x1, [x19]
        kMethod ? 0xf940000au : 0xd503201fu,  // ldr x10, [x0]      or nop
        kMethod ? 0xf8696950u : 0xaa0903f0u,  // ldr x16, [x10, x9] or mov x16, x9
        0xa9410e62,                         // ldp x2, x3, [x19, #16]
        0xa9421664,                         // ldp x4, x5, [x19, #32]
        0xa9431e66,                         // ldp x6, x7, [x19, #48]
        0xd63f0200,                         // blr x16
        0xf9004660,                         // str x0, [x19, #136]
        0x910003bf,                         // mov sp, x29
        0xf9400bf3,                         // ldr x19, [sp, #16]
        0xa8c27bfd,                         // ldp x29, x30, [sp], #32
        0xd65f03c0,                         // ret
    };
    return WrapGuestFunction(GuestType(reinterpret_cast<Entry>(MakeGuestExecRegion(code))),
                             kMethod ? "itf-method-caller" : "itf-function-caller");
  }();
  entry(call);
}

// A guest callback. It stores all argument registers and returns a set value.
struct ItfGuestRecord {
  uint64_t args[8];
  uint64_t calls;
  uint64_t result;
};
static_assert(offsetof(ItfGuestRecord, calls) == 64);
static_assert(offsetof(ItfGuestRecord, result) == 72);
ItfGuestRecord itf_guest_record;
uint64_t itf_callback_result;

GuestAddr ItfGuestCallback() {
  static const GuestAddr address = [] {
    const uint64_t record = ToGuestAddr(&itf_guest_record);
    const uint32_t code[] = {
        0x58000149,  // ldr x9, record
        0xa9000520,  // stp x0, x1, [x9]
        0xa9010d22,  // stp x2, x3, [x9, #16]
        0xa9021524,  // stp x4, x5, [x9, #32]
        0xa9031d26,  // stp x6, x7, [x9, #48]
        0xf940212a,  // ldr x10, [x9, #64]
        0x9100054a,  // add x10, x10, #1
        0xf900212a,  // str x10, [x9, #64]
        0xf9402520,  // ldr x0, [x9, #72]
        0xd65f03c0,  // ret
        static_cast<uint32_t>(record),
        static_cast<uint32_t>(record >> 32),
    };
    return MakeGuestExecRegion(code);
  }();
  return address;
}

template <typename Itf>
struct ItfTable {
  using Table = std::remove_cv_t<std::remove_pointer_t<std::remove_cv_t<std::remove_pointer_t<Itf>>>>;
  Table table{};
  const Table* pointer = &table;
  Itf self() { return &pointer; }

  // The product has to install a trampoline for every method of the table.
  bool Wrapped() const {
    void* methods[sizeof(Table) / sizeof(void*)];
    static_assert(sizeof(methods) == sizeof(Table));
    std::memcpy(methods, &table, sizeof(table));
    for (size_t i = 0; i < std::size(methods); ++i) {
      if (methods[i] == nullptr || UnwrapHostFunction(ToGuestAddr(methods[i])) == nullptr) {
        ADD_FAILURE() << "Method " << i << " has no trampoline";
        return false;
      }
    }
    return true;
  }
};
template <typename Itf>
ItfTable<Itf> itf_tables;

// Return values differ between the methods too.
uint32_t ItfPlannedResult(uint32_t id) {
  return itf_vector == 0 ? 0x80000003u + id * 5u : 1u + id * 3u;
}

uint32_t ItfHostResult(uint32_t id) {
  const ItfControl& control = ItfGetControl();
  return ItfPlannedResult(id) ^ (control.kind == "result" ? static_cast<uint32_t>(control.first) : 0u);
}

// The memory behind a pointer argument, on the host side of the call.
template <typename T>
void ItfReceive([[maybe_unused]] size_t slot, [[maybe_unused]] T value) {
  if constexpr (std::is_pointer_v<T>) {
    using P = std::remove_pointer_t<T>;
    if constexpr (!std::is_function_v<P>) {
      if (ItfWord(value) != ToGuestAddr(itf_buffers[slot].data)) {
        return;  // The argument itself is already wrong.
      }
      uint8_t* data = itf_buffers[slot].data;
      ItfAppendBytes(&itf_observed.inputs, data, ItfInputBytes<P>());
      if constexpr (!std::is_const_v<P>) {
        for (size_t i = 0; i < ItfOutputBytes<P>(); ++i) {
          data[i] = ItfOutputByte(slot, i);
        }
        const ItfControl& control = ItfGetControl();
        if (control.kind == "output" && control.first == slot) {
          data[control.second % ItfOutputBytes<P>()] ^= 1;
        }
      }
    }
  }
}

template <uint32_t kId, typename F>
struct ItfMethod;
template <uint32_t kId, typename R, typename Self, typename... A>
struct ItfMethod<kId, R (*)(Self, A...)> {
  static R Host(Self self, A... args) {
    ++itf_observed.calls;
    itf_observed.id = kId;
    itf_observed.args = {ItfWord(self), ItfWord(args)...};
    itf_observed.inputs.clear();
    [[maybe_unused]] size_t slot = 1;
    (ItfReceive<A>(slot++, args), ...);
    if constexpr (!std::is_void_v<R>) {
      static_assert(std::is_unsigned_v<R> && sizeof(R) == sizeof(uint32_t));
      return ItfHostResult(kId);
    }
  }
};

// The guest side of the same argument, and everything expected from it.
template <typename T>
void ItfPrepare(size_t slot, ItfCall* call, ItfWords* args, [[maybe_unused]] ItfWords* inputs,
                [[maybe_unused]] ItfWords* outputs) {
  if constexpr (std::is_pointer_v<T>) {
    using P = std::remove_pointer_t<T>;
    static_assert(!std::is_function_v<P>);
    uint8_t* data = itf_buffers[slot].data;
    call->args[slot] = ToGuestAddr(data);
    args->push_back(ToGuestAddr(data));
    ItfAppendBytes(inputs, data, ItfInputBytes<P>());
    if constexpr (!std::is_const_v<P>) {
      uint8_t planned[ItfOutputBytes<P>()];
      for (size_t i = 0; i < sizeof(planned); ++i) {
        planned[i] = ItfOutputByte(slot, i);
      }
      ItfAppendBytes(outputs, planned, sizeof(planned));
    }
  } else {
    const T value = ItfPlanned<T>(slot);
    call->args[slot] = ItfRegister(value);
    args->push_back(ItfWord(value));
  }
}

template <typename T>
void ItfReadOutput([[maybe_unused]] size_t slot, [[maybe_unused]] ItfWords* words) {
  if constexpr (std::is_pointer_v<T>) {
    using P = std::remove_pointer_t<T>;
    if constexpr (!std::is_const_v<P>) {
      ItfAppendBytes(words, itf_buffers[slot].data, ItfOutputBytes<P>());
    }
  }
}

void ItfApplyControl(ItfCall* call) {
  const ItfControl& control = ItfGetControl();
  const size_t slot = control.first % kItfArgs;
  if (control.kind == "arg") {
    call->args[slot] ^= control.second;
  } else if (control.kind == "swap") {
    std::swap(call->args[slot], call->args[control.second % kItfArgs]);
  } else if (control.kind == "slot") {
    call->target += control.first * sizeof(void*);
  } else if (control.kind == "input") {
    itf_buffers[slot].data[control.second % kItfBlob] ^= 1;
  }
}

std::string ItfHex(const ItfWords& words) {
  std::string text;
  char buffer[24];
  for (uint64_t word : words) {
    std::snprintf(buffer, sizeof(buffer), "%" PRIx64 ",", word);
    text += buffer;
  }
  return text;
}

void ItfReceipt(const char* key, const ItfWords& expected, const ItfWords& actual) {
  std::printf("C_ITF\t%s\t%d\t%s\t%s\n", key, itf_vector, ItfHex(expected).c_str(), ItfHex(actual).c_str());
  std::fflush(stdout);  // Keep the vectors that were complete before a fault.
  EXPECT_EQ(expected, actual);
}

// Words of a receipt: method, calls, result, arguments, memory that the host
// read, memory that it wrote, damaged guard bytes.
template <uint32_t kId, typename F>
struct ItfCase;
template <uint32_t kId, typename R, typename Self, typename... A>
struct ItfCase<kId, R (*)(Self, A...)> {
  static_assert(sizeof...(A) < kItfArgs);
  static void Run(const char* key, Self self, size_t offset) {
    constexpr bool kVoid = std::is_void_v<R>;
    for (int vector = 0; vector < 2; ++vector) {
      ItfReset(vector);
      ItfCall call = ItfNewCall();
      ItfWords args{ItfWord(self)};
      ItfWords inputs;
      ItfWords outputs;
      call.args[0] = ItfWord(self);
      call.target = offset;
      [[maybe_unused]] size_t slot = 1;
      (ItfPrepare<A>(slot++, &call, &args, &inputs, &outputs), ...);
      ItfWords expected{kId, 1, kVoid ? 0 : ItfPlannedResult(kId)};
      ItfAppend(&expected, args);
      ItfAppend(&expected, inputs);
      ItfAppend(&expected, outputs);
      expected.push_back(0);

      ItfApplyControl(&call);
      ItfInvoke<true>(&call);

      // Only w0 carries a 32-bit result.
      ItfWords actual{itf_observed.id, itf_observed.calls, kVoid ? 0 : static_cast<uint32_t>(call.result)};
      ItfAppend(&actual, itf_observed.args);
      ItfAppend(&actual, itf_observed.inputs);
      slot = 1;
      (ItfReadOutput<A>(slot++, &actual), ...);
      actual.push_back(ItfDamagedGuards());
      ItfReceipt(key, expected, actual);
    }
  }
};

// Words of a receipt for a callback registration: method, calls, result,
// interface, callback given, context; calls of the guest callback, its
// arguments and its result; then calls, callback given, guest calls and result
// after the guest took the callback back with a null pointer.
template <uint32_t kId, typename F>
struct ItfCallbackCase;
template <uint32_t kId, typename R, typename Self, typename CR, typename... CA>
struct ItfCallbackCase<kId, R (*)(Self, CR (*)(CA...), void*)> {
  using Indexes = std::index_sequence_for<CA...>;
  static_assert(sizeof...(CA) >= 2 && sizeof...(CA) <= 8);
  static_assert(std::is_unsigned_v<R> && sizeof(R) == sizeof(uint32_t));
  static_assert(std::is_void_v<CR> || std::is_same_v<CR, R>);
  static constexpr size_t kFirstSlot = 8;

  template <typename T, size_t kIndex>
  static T Argument([[maybe_unused]] Self self, [[maybe_unused]] void* context, [[maybe_unused]] bool fired) {
    if constexpr (kIndex == 0) {
      return self;
    } else if constexpr (kIndex == 1) {
      return context;
    } else if constexpr (std::is_pointer_v<T>) {
      return reinterpret_cast<T>(itf_buffers[kFirstSlot + kIndex].data);
    } else {
      T value = ItfPlanned<T>(kFirstSlot + kIndex);
      const ItfControl& control = ItfGetControl();
      if (fired && control.kind == "callback" && control.first == kIndex) {
        value = static_cast<T>(value ^ static_cast<T>(control.second));
      }
      return value;
    }
  }

  template <size_t... I>
  static std::tuple<CA...> Arguments(Self self, void* context, bool fired, std::index_sequence<I...>) {
    return std::tuple<CA...>{Argument<CA, I>(self, context, fired)...};
  }

  template <typename T>
  static uint64_t FromRegister(uint64_t raw) {
    if constexpr (std::is_pointer_v<T>) {
      return raw;
    } else {
      return ItfWord(static_cast<T>(raw));
    }
  }

  template <size_t... I>
  static ItfWords GuestArguments(std::index_sequence<I...>) {
    return {FromRegister<CA>(itf_guest_record.args[I])...};
  }

  static R Host(Self self, CR (*callback)(CA...), void* context) {
    ++itf_observed.calls;
    itf_observed.id = kId;
    itf_observed.args = {ItfWord(self), callback != nullptr, ItfWord(context)};
    if (callback != nullptr) {
      const std::tuple<CA...> args = Arguments(self, context, true, Indexes{});
      if constexpr (std::is_void_v<CR>) {
        std::apply(callback, args);
      } else {
        itf_callback_result = ItfWord(std::apply(callback, args));
      }
    }
    return ItfHostResult(kId);
  }

  static void Run(const char* key, Self self, size_t offset) {
    for (int vector = 0; vector < 2; ++vector) {
      ItfReset(vector);
      itf_guest_record = {};
      itf_callback_result = 0;
      const uint32_t planned = ItfPlanned<uint32_t>(kFirstSlot);
      itf_guest_record.result = ItfRegister(planned);
      void* context = itf_buffers[1].data;
      ItfCall call = ItfNewCall();
      call.args[0] = ItfWord(self);
      call.args[1] = ItfGuestCallback();
      call.args[2] = ToGuestAddr(itf_buffers[1].data);
      call.target = offset;
      ItfWords expected{kId, 1, ItfPlannedResult(kId), ItfWord(self), 1, ItfWord(context), 1};
      std::apply([&](auto... arg) { (expected.push_back(ItfWord(arg)), ...); },
                 Arguments(self, context, false, Indexes{}));
      expected.push_back(std::is_void_v<CR> ? 0 : planned);

      ItfApplyControl(&call);
      ItfInvoke<true>(&call);

      ItfWords actual{itf_observed.id, itf_observed.calls, static_cast<uint32_t>(call.result)};
      ItfAppend(&actual, itf_observed.args);
      actual.push_back(itf_guest_record.calls);
      ItfAppend(&actual, GuestArguments(Indexes{}));
      actual.push_back(itf_callback_result);

      ItfAppend(&expected, {1, 0, 1, ItfPlannedResult(kId)});
      itf_observed = {};
      call = ItfNewCall();
      call.args[0] = ItfWord(self);
      call.args[1] = 0;
      call.args[2] = ToGuestAddr(itf_buffers[1].data);
      call.target = offset;
      ItfInvoke<true>(&call);
      ItfAppend(&actual, {itf_observed.calls, itf_observed.args.size() == 3 ? itf_observed.args[1] : 2,
                          itf_guest_record.calls, static_cast<uint32_t>(call.result)});
      ItfReceipt(key, expected, actual);
    }
  }
};

// Guest address of the create function, bound as InterceptSymbol binds a row
// that has its own thunk.
template <size_t kRows>
GuestAddr ItfCreateAddress(const KnownTrampoline (&rows)[kRows], const char* name) {
  for (const KnownTrampoline& row : rows) {
    if (std::strcmp(row.name, name) == 0) {
      const uint32_t code[] = {0xd4200000, 0xd4200000};  // brk #0
      const GuestAddr address = MakeGuestExecRegion(code);
      MakeTrampolineCallable(address, false, row.marshal_and_call, row.thunk, name);
      return address;
    }
  }
  return kNullGuestAddr;
}

template <typename ObjectItf, typename Itf, typename Id>
Itf ItfObtain(GuestAddr create, [[maybe_unused]] Id id) {
  if (create == kNullGuestAddr) {
    ADD_FAILURE() << "The create function is not registered";
    return nullptr;
  }
  ObjectItf object = nullptr;
  ItfCall call = ItfNewCall();
  std::fill_n(call.args, 6, uint64_t{0});
  call.args[0] = ToGuestAddr(&object);
  call.target = create;
  ItfInvoke<false>(&call);
  if (static_cast<uint32_t>(call.result) != 0 || object != itf_tables<ObjectItf>.self()) {
    ADD_FAILURE() << "The create function did not return the object";
    return nullptr;
  }
  if (!itf_tables<ObjectItf>.Wrapped()) {
    return nullptr;
  }
  if constexpr (std::is_same_v<Itf, ObjectItf>) {
    return object;
  } else {
    using ObjectTable = typename ItfTable<ObjectItf>::Table;
    Itf itf = nullptr;
    call = ItfNewCall();
    call.args[0] = ToGuestAddr(object);
    call.args[1] = ToGuestAddr(id);
    call.args[2] = ToGuestAddr(&itf);
    call.target = offsetof(ObjectTable, GetInterface);
    ItfInvoke<true>(&call);
    if (static_cast<uint32_t>(call.result) != 0 || itf != itf_tables<Itf>.self()) {
      ADD_FAILURE() << "GetInterface did not return the interface";
      return nullptr;
    }
    return itf_tables<Itf>.Wrapped() ? itf : nullptr;
  }
}

}  // namespace
}  // namespace berberis
