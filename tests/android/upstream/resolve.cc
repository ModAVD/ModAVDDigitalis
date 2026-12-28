// SPDX-License-Identifier: Apache-2.0
// ARM64 dynamic SDK probe. Resolve advertised guest symbols without calling
// them (safe even for functions requiring hardware or privileged services).
#include <dlfcn.h>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <map>
#include <string>

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  std::ifstream input(argv[1]);
  if (!input) return 2;
  std::map<std::string, void*> libraries;
  for (const char* lib : {"libc", "libm", "libandroid"}) {
    std::string name = std::string(lib) + ".so";
    libraries[lib] = dlopen(name.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!libraries[lib]) {
      const char* error = dlerror();
      std::cerr << "dlopen " << name << ": " << (error ? error : "unknown") << '\n';
    }
  }
  std::string key;
  while (std::getline(input, key)) {
    if (key.rfind("resolve:", 0) != 0) return 2;
    auto colon = key.find(':', 8);
    if (colon == std::string::npos) return 2;
    auto lib = key.substr(8, colon - 8);
    auto sym = key.substr(colon + 1);
    if (libraries.find(lib) == libraries.end() || sym.empty()) return 2;
    void* address = nullptr;
    std::string module = "-";
    if (libraries[lib]) {
      dlerror();
      address = dlsym(libraries[lib], sym.c_str());
      const char* error = dlerror();
      if (error) {
        address = nullptr;
        std::cerr << key << ": " << error << '\n';
      }
      Dl_info info{};
      if (address && dladdr(address, &info) && info.dli_fname) {
        module = info.dli_fname;
        module = module.substr(module.find_last_of('/') + 1);
      }
    }
    std::cout << "C_RESOLVE\t" << key << '\t' << std::hex
              << reinterpret_cast<uintptr_t>(address) << '\t' << module << '\n';
  }
  for (auto [lib, handle] : libraries) if (handle) dlclose(handle);
  return input.eof() ? 0 : 2;
}
