/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "berberis/code_gen_lib/code_gen_lib.h"

#include "berberis/assembler/x86_64.h"

namespace berberis {

void EmitStoreMappedRegsIfNeeded(x86_64::Assembler* /*as*/) {
  // This feature is not currently enabled for riscv64.
}

void EmitLoadMappedRegsIfNeeded(x86_64::Assembler* /*as*/) {
  // This feature is not currently enabled for riscv64.
}

void EmitPendingFenceIfNeeded(x86_64::Assembler* /*as*/) {
  // The riscv64 translators emit every fence where it belongs.
}

}  // namespace berberis
