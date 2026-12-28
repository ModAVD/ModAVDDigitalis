/*
 * Copyright (C) 2024 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "gtest/gtest.h"

#include <cstdlib>
#include <string>

#include "berberis/base/config_globals.h"
#include "berberis/runtime/berberis.h"

// Validate all MachineIR, on top of the flags configured for this run. Static
// initializers read the flags already, so this has to run before them.
__attribute__((constructor(101))) static void EnableIrCheck() {
  berberis::ConfigStr configured("BERBERIS_FLAGS", "ro.berberis.flags");
  std::string flags = "enable-ir-check";
  if (configured.get()) {
    flags = std::string(configured.get()) + "," + flags;
  }
  setenv("BERBERIS_FLAGS", flags.c_str(), 1);
}

int main(int argc, char** argv) {
  testing::InitGoogleTest(&argc, argv);
  berberis::InitBerberis();
  return RUN_ALL_TESTS();
}
