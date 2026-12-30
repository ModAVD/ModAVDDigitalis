// SPDX-License-Identifier: Apache-2.0
// ARM64 dynamic SDK probe. Resolve advertised guest symbols of one library without
// calling them (safe even for functions requiring hardware or privileged services),
// and read the contents of its exported data variables.
//
// One process per library: the bridge stops the whole process if the host has no
// library of that name, which must not take the other libraries' results with it.
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace {

struct Request {
  std::string key;
  std::string symbol;
  std::string kind;
};

std::string Hex(const void* data, size_t size) {
  std::string text;
  char byte[3];
  for (size_t i = 0; i < size; ++i) {
    snprintf(byte, sizeof(byte), "%02x", static_cast<const unsigned char*>(data)[i]);
    text += byte;
  }
  return text;
}

// The contents behind a variable, never an address: "-" means that it holds null.
std::string Contents(const std::string& kind, void* address) {
  if (kind == "environ") {
    // The library's own setenv() and getenv() must work on this very list.
    const char value[] = "resolve-probe";
    if (setenv("DIGITALIS_ENVIRON_PROBE", value, 1) != 0) return "-";
    const std::string entry = std::string("DIGITALIS_ENVIRON_PROBE=") + value;
    char** list = *static_cast<char***>(address);
    const char* known = getenv("DIGITALIS_ENVIRON_PROBE");
    int found = 0;
    for (; list != nullptr && *list != nullptr; ++list) {
      if (entry == *list && known == *list + entry.size() - strlen(value)) ++found;
    }
    return found == 1 ? Hex(entry.data(), entry.size()) : "-";
  }
  const void* target = *static_cast<void**>(address);
  if (target == nullptr) return "-";
  if (kind == "uuid") return Hex(target, 16);
  return Hex(target, strnlen(static_cast<const char*>(target), 256));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) return 2;
  std::ifstream input(argv[1]);
  if (!input) return 2;
  // Every line leaves the process before the next lookup. If the process stops, the
  // lines so far are still its answer.
  setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
  const std::string library = argv[2];
  std::vector<Request> functions;
  std::vector<Request> variables;
  std::string line;
  while (std::getline(input, line)) {
    const size_t tab = line.find('\t');
    if (tab == std::string::npos) return 2;
    const std::string key = line.substr(0, tab);
    const std::string kind = line.substr(tab + 1);
    const size_t first = key.find(':');
    const size_t second = first == std::string::npos ? first : key.find(':', first + 1);
    if (second == std::string::npos || second + 1 == key.size()) return 2;
    if (key.substr(first + 1, second - first - 1) != library) continue;
    (kind == "symbol" ? functions : variables).push_back({key, key.substr(second + 1), kind});
  }
  if (!input.eof() || (functions.empty() && variables.empty())) return 2;

  const std::string name = library + ".so";
  void* handle = dlopen(name.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (handle == nullptr) {
    const char* error = dlerror();
    printf("C_NOTE\tdlopen %s: %s\n", name.c_str(), error != nullptr ? error : "unknown");
  }
  // Variables come last: reading them follows a pointer.
  for (const std::vector<Request>* requests : {&functions, &variables}) {
    for (const Request& request : *requests) {
      void* address = nullptr;
      std::string module = "-";
      if (handle != nullptr) {
        dlerror();
        address = dlsym(handle, request.symbol.c_str());
        const char* error = dlerror();
        if (error != nullptr) {
          address = nullptr;
          printf("C_NOTE\t%s: %s\n", request.key.c_str(), error);
        }
        Dl_info info{};
        if (address != nullptr && dladdr(address, &info) != 0 && info.dli_fname != nullptr) {
          module = info.dli_fname;
          module = module.substr(module.find_last_of('/') + 1);
        }
      }
      if (request.kind == "symbol") {
        printf("C_RESOLVE\t%s\t%" PRIxPTR "\t%s\n",
               request.key.c_str(),
               reinterpret_cast<uintptr_t>(address),
               module.c_str());
      } else {
        printf("C_VARIABLE\t%s\t%s\t%s\t%s\n",
               request.key.c_str(),
               module.c_str(),
               request.kind.c_str(),
               address != nullptr ? Contents(request.kind, address).c_str() : "-");
      }
    }
  }
  if (handle != nullptr) dlclose(handle);
  return 0;
}
