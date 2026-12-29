// SPDX-License-Identifier: Apache-2.0
// Real ProxyLibraryBuilder::Build/InterceptSymbol, test-only local host DSO.
// Observe the ordinary scalar forwarding path, not private builder state.
#include <vector>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <iterator>
#include <sstream>
#include <string>

#include "gtest/gtest.h"
#include "berberis/guest_abi/function_wrappers.h"
#include "berberis/guest_abi/guest_arguments.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/proxy_loader/proxy_library_builder.h"
#include "berberis/runtime/berberis.h"
#include "berberis/runtime_primitives/translation_cache.h"
#include "berberis/test_utils/testing_run_generated_code.h"

extern "C" void digitalis_ci_builder_reset();
extern "C" void digitalis_ci_builder_read(uint64_t*);
extern "C" void digitalis_ci_builder_explicit(uint32_t, uint64_t);
extern "C" void* __real_dlopen(const char*, int);

namespace {
constexpr char kLibrary[] = "libdigitalis_ci_builder_targets.so";
constexpr char kVulkanLibrary[] = "libvulkan.so";
bool test_vulkan_alias;
uint64_t loads;
}  // namespace

// The Android loader may accept RTLD_GLOBAL alone; glibc requires a loading
// mode. Adapt only this host-only test DSO's call and retain real dlsym.
// In the scoped synthetic Vulkan Builder probe, supply the same test DSO
// instead of any real Vulkan library while the actual Builder receives its
// Vulkan library name. No other test or product library loading is changed.
extern "C" void* __wrap_dlopen(const char* name, int flags) {
  if (name && (std::strcmp(name, kLibrary) == 0 ||
               (test_vulkan_alias && std::strcmp(name, kVulkanLibrary) == 0))) {
    ++loads;
    if (!(flags & (RTLD_LAZY | RTLD_NOW))) {
      flags |= RTLD_LAZY;
    }
    return __real_dlopen(kLibrary, flags);
  }
  return __real_dlopen(name, flags);
}

namespace berberis {
namespace {
uint64_t marshal_calls;
uint64_t marshal_tag;
uint64_t override_calls;
uint64_t missing_calls;

using Shared = void(uint32_t, uint64_t);
using SignedPeer = void(int32_t, uint64_t);
using Unique = void(uint32_t);
using FloatArg = void(float);
using NonVoid = uint64_t(uint32_t, uint64_t);
using Return32 = uint32_t(uint32_t, uint64_t);
enum class Probe { None, VulkanVoid, OtherVoid, VulkanReturn32, OtherReturn32 };

template <typename Signature, uint64_t Tag>
void ObservedMarshal(HostCode callee, ThreadState* state) {
  ++marshal_calls;
  marshal_tag = Tag;
  if (callee == AsHostCode(DoBadThunk)) {
    // Observe the actual fallback route safely; don't invoke a bad thunk.
    ++missing_calls;
    return;
  }
  const TrampolineFunc actual = GetTrampolineFunc<Signature>();
  actual(callee, state);
}

template <typename Signature, uint64_t Tag>
auto Binding() {
  auto binding = GetTrampolineFunc<Signature>();
  // The actual binding supplies the direct ABI metadata. Equal typed test
  // signatures use the same observable ordinary marshaller. Different tags
  // make distinct ordinary marshaller identities observable, even under ICF.
  binding.func = &ObservedMarshal<Signature, Tag>;
  return binding;
}

void ObserveOverride(HostCode payload, ThreadState* state) {
  ++override_calls;
  const auto* chain = static_cast<const ChainedTrampoline*>(payload);
  chain->marshal_and_call(chain->thunk, state);
}

using Receipt = std::vector<uint64_t>;
std::string HexReceipt(const Receipt& values) {
  std::ostringstream stream;
  for (auto v : values) {
    stream << std::hex << v << ',';
  }
  return stream.str();
}

void RunCase(const char* key,
             const char* symbol,
             uint64_t target_id,
             uint64_t expected_marshal,
             uint64_t expected_override = 0,
             bool singleton = false,
             Probe probe = Probe::None) {
  InitBerberis();
  const auto load_before = loads;
  const KnownTrampoline shared[] = {
      {"digitalis_ci_builder_shared_a", Binding<Shared, 1>(), nullptr},
      {"digitalis_ci_builder_shared_b", Binding<Shared, 1>(), nullptr},
      {"digitalis_ci_builder_signed_peer", Binding<SignedPeer, 2>(), nullptr},
      {"digitalis_ci_builder_unique", Binding<Unique, 3>(), nullptr},
      {"digitalis_ci_builder_explicit", Binding<Shared, 1>(),
       std::bit_cast<void*>(&digitalis_ci_builder_explicit)},
      // Both otherwise shared-signature pairs must take the ordinary path:
      // float arguments and non-void results are not direct-void bindings.
      {"digitalis_ci_builder_float_arg", Binding<FloatArg, 4>(), nullptr},
      {"digitalis_ci_builder_float_peer", Binding<FloatArg, 4>(), nullptr},
      {"digitalis_ci_builder_nonvoid_a", Binding<NonVoid, 5>(), nullptr},
      {"digitalis_ci_builder_nonvoid_b", Binding<NonVoid, 5>(), nullptr},
      {"digitalis_ci_builder_override", Binding<Shared, 1>(), nullptr},
      {"digitalis_ci_builder_missing", Binding<Shared, 1>(), nullptr},
  };
  const KnownTrampoline isolated[] = {
      {"digitalis_ci_builder_singleton", Binding<Shared, 1>(), nullptr},
  };
  const KnownTrampoline isolated_return32[] = {
      {"digitalis_ci_builder_result32", Binding<Return32, 6>(), nullptr},
  };
  static const KnownTrampoline overrides[] = {
      {"digitalis_ci_builder_override", ObserveOverride, nullptr},
  };
  ProxyLibraryBuilder builder;
  if (probe != Probe::None) {
    // Same exact one-entry table and fake target with different real Builder
    // library names. Only the scoped test loader alias is substituted.
    const bool vulkan = probe == Probe::VulkanVoid || probe == Probe::VulkanReturn32;
    const bool result32 = probe == Probe::VulkanReturn32 || probe == Probe::OtherReturn32;
    test_vulkan_alias = vulkan;
    builder.Build(vulkan ? kVulkanLibrary : kLibrary, 1,
                  result32 ? isolated_return32 : isolated, 0, nullptr);
    test_vulkan_alias = false;
  } else if (singleton) {
    // A one-row Builder must not borrow a peer from another Builder/table.
    ProxyLibraryBuilder other;
    other.Build(kLibrary, std::size(shared), shared, 0, nullptr);
    builder.Build(kLibrary, std::size(isolated), isolated, 0, nullptr);
  } else {
    ProxyLibraryBuilder::RegisterExtraTrampolineOverrides(kLibrary, overrides, std::size(overrides));
    builder.Build(kLibrary, std::size(shared), shared, 0, nullptr);
  }
  const uint64_t expected_loads = singleton ? 2 : 1;
  ASSERT_EQ(expected_loads, loads - load_before);
  // Only process-local aligned test objects, not actual guest or service code.
  uint32_t guest_pc = 0;
  uint32_t return_pc = 0;
  const GuestAddr pc = ToGuestAddr(&guest_pc);
  builder.InterceptSymbol(pc, symbol);
  auto* entry = TranslationCache::GetInstance()->LookupGuestCodeEntryUnsafeForTesting(pc);
  ASSERT_NE(nullptr, entry);
  ASSERT_EQ(GuestCodeEntry::Kind::kGuestWrapped, entry->kind);
  HostCode code = AsHostCode(entry->host_code->load());
  ASSERT_NE(nullptr, code);

  for (int vector = 0; vector < 2; ++vector) {
    digitalis_ci_builder_reset();
    marshal_calls = marshal_tag = override_calls = missing_calls = 0;
    ThreadState state{};
    const uint32_t arg0 = vector ? 0x9abc1234u : 0u;
    const uint64_t arg1 = vector ? 0x1122334455667788ULL : 0ULL;
    const uint32_t fp = vector ? 0x3fc00000u : 0u;  // 1.5f
    state.cpu.x[0] = 0xddaabbcc00000000ULL | arg0;
    state.cpu.x[1] = arg1;
    state.cpu.v[0] = static_cast<__uint128_t>(fp);
    SetLinkRegister(state.cpu, ToGuestAddr(&return_pc));
    TestingRunGeneratedCode(&state, code, ToGuestAddr(&return_pc));

    uint64_t record[4]{};
    digitalis_ci_builder_read(record);
    const bool absent = (target_id == 0);
    const bool float_arg = target_id == 6 || target_id == 9;
    // Load count, target count/id/arguments, ordinary marshaller count/tag,
    // chained override count, missing placeholder count and actual return PC.
    // The two non-void cases also observe their real guest return register.
    Receipt expected{expected_loads, absent ? 0ULL : 1ULL, target_id,
                     absent ? 0ULL : float_arg ? fp : arg0,
                     absent || target_id == 4 || float_arg ? 0ULL : arg1,
                     expected_marshal ? 1ULL : 0ULL, expected_marshal,
                     expected_override, absent ? 1ULL : 0ULL, 1ULL};
    Receipt actual{loads - load_before, record[0], record[1], record[2], record[3],
                   marshal_calls, marshal_tag, override_calls, missing_calls,
                   static_cast<uint64_t>(state.cpu.insn_addr == ToGuestAddr(&return_pc))};
    if (target_id == 12) {
      // Both Vulkan return32 and the identical non-Vulkan ordinary control
      // must materialize only the low W0 bits, irrespective of entry X0.
      expected.push_back(vector ? 0x80000013ULL : 0x12345678ULL);
      actual.push_back(state.cpu.x[0]);
    } else if (target_id == 10 || target_id == 11) {
      // Independently calculated constants for the known two vector inputs.
      expected.push_back(target_id == 10
          ? (vector ? 0x1234abcd9abc1234ULL : 0x1234abcd00000000ULL)
          : (vector ? 0x1122334655667789ULL : 0x0000000200000001ULL));
      actual.push_back(state.cpu.x[0]);
    }
    std::printf("C_FORWARD\t%s\t%d\t%s\t%s\n", key, vector,
                HexReceipt(expected).c_str(), HexReceipt(actual).c_str());
    EXPECT_EQ(expected, actual);
  }
}

#define BUILDER_CASE(name, target, marshal, override_count, singleton) \
  TEST(DISABLED_DigitalisForwardMock, builder_##name) { \
    RunCase("mock:builder:" #name, "digitalis_ci_builder_" #name, target, marshal, override_count, singleton); \
  }

BUILDER_CASE(shared_a, 1, 0, 0, false)
BUILDER_CASE(shared_b, 2, 0, 0, false)
BUILDER_CASE(signed_peer, 3, 2, 0, false)
BUILDER_CASE(unique, 4, 3, 0, false)
BUILDER_CASE(explicit, 5, 1, 0, false)
BUILDER_CASE(float_arg, 6, 4, 0, false)
BUILDER_CASE(float_peer, 9, 4, 0, false)
BUILDER_CASE(nonvoid_a, 10, 5, 0, false)
BUILDER_CASE(nonvoid_b, 11, 5, 0, false)
BUILDER_CASE(override, 7, 1, 1, false)
BUILDER_CASE(singleton, 8, 1, 0, true)
BUILDER_CASE(missing, 0, 1, 0, false)
#undef BUILDER_CASE

TEST(DISABLED_DigitalisForwardMock, builder_vulkan_void) {
  RunCase("mock:builder:vulkan_void", "digitalis_ci_builder_singleton",
          8, 0, 0, false, Probe::VulkanVoid);
}
TEST(DISABLED_DigitalisForwardMock, builder_other_void) {
  RunCase("mock:builder:other_void", "digitalis_ci_builder_singleton",
          8, 1, 0, false, Probe::OtherVoid);
}
TEST(DISABLED_DigitalisForwardMock, builder_vulkan_return32) {
  RunCase("mock:builder:vulkan_return32", "digitalis_ci_builder_result32",
          12, 0, 0, false, Probe::VulkanReturn32);
}
TEST(DISABLED_DigitalisForwardMock, builder_other_return32) {
  RunCase("mock:builder:other_return32", "digitalis_ci_builder_result32",
          12, 6, 0, false, Probe::OtherReturn32);
}
}  // namespace
}  // namespace berberis

