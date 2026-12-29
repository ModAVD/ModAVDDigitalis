// SPDX-License-Identifier: Apache-2.0
#include <android/fdsan.h>
#include <elf.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
namespace {
bool Cpu() {
  std::ifstream in("/proc/cpuinfo"); if(!in) { puts("cpuinfo not readable"); return false; }
  std::string line; std::set<int> ids; int arm=0;
  while (std::getline(in,line)) {
    auto p=line.find(':'); if(p==line.npos) continue;
    auto key=line.substr(0,p); key.erase(key.find_last_not_of(" \t")+1);
    std::istringstream v(line.substr(p+1));
    if(key=="processor") { int n; if(!(v>>n)||n<0||!ids.insert(n).second) { printf("bad line: %s\n",line.c_str()); return false; } }
    if(key=="CPU architecture") { int n; if(!(v>>n)||n!=8) { printf("bad line: %s\n",line.c_str()); return false; } ++arm; }
  }
  long expected=sysconf(_SC_NPROCESSORS_ONLN);
  // Say what was counted even if it is wrong: the values are the evidence.
  printf("cpu=%ld,%d,%zu\n",expected,arm,ids.size());
  if(expected<=0||ids.size()!=static_cast<size_t>(expected)||arm!=expected) return false;
  for (int n=0;n<expected;++n) if(!ids.count(n)) { printf("no processor %d\n",n); return false; }
  return true;
}
bool GuestElf(int fd,Elf64_Ehdr& h) {
  return fd>=0 && pread(fd,&h,sizeof(h),0)==sizeof(h) &&
      !memcmp(h.e_ident,ELFMAG,SELFMAG) && h.e_ident[EI_CLASS]==ELFCLASS64 &&
      h.e_machine==EM_AARCH64;
}
bool Alias(const char* alias,const char* canonical) {
  int a=open(alias,O_RDONLY|O_CLOEXEC), b=open(canonical,O_RDONLY|O_CLOEXEC);
  struct stat sa{},sb{}; Elf64_Ehdr x{},y{};
  const bool arm_a=GuestElf(a,x), arm_b=GuestElf(b,y);
  const bool same=arm_a&&arm_b&&!fstat(a,&sa)&&!fstat(b,&sb)&&
      sa.st_dev==sb.st_dev&&sa.st_ino==sb.st_ino&&!memcmp(&x,&y,sizeof(x));
  if(!same)printf("%s: open=%d,%d arm64=%d,%d same=0\n",canonical,a>=0,b>=0,arm_a,arm_b);
  if(a>=0)close(a);
  if(b>=0)close(b);
  return same;
}
bool Library(bool mutant) {
  char name[]="/data/local/tmp/digitalis-d12-XXXXXX";
  char* dir=mkdtemp(name); if(!dir)return false;
  std::string root(dir),seed=root+"/seed",script=root+"/libc++.so";
  constexpr char source[]="INPUT(-lc++_shared)\n"; int fd=open(seed.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
  bool ok=fd>=0&&write(fd,source,sizeof(source)-1)==ssize_t(sizeof(source)-1);
  if (fd>=0) close(fd);
  ok=ok&&!rename(seed.c_str(),script.c_str())&&Alias(script.c_str(),"/system/lib64/arm64/libc++.so");
  unlink(script.c_str());
  // An actual ELF-magic file must stay our file rather than being redirected.
  std::array<unsigned char,80> bytes{}; memcpy(bytes.data(),ELFMAG,SELFMAG);
  bytes[31]=mutant?22:163; fd=open(seed.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
  ok=ok&&fd>=0&&write(fd,bytes.data(),bytes.size())==ssize_t(bytes.size());
  if(fd>=0)close(fd);
  ok=ok&&!rename(seed.c_str(),script.c_str()); fd=open(script.c_str(),O_RDONLY|O_CLOEXEC);
  unsigned char value=0;ok=ok&&fd>=0&&pread(fd,&value,1,31)==1;
  if(fd>=0)close(fd);
  unlink(script.c_str()); unlink(seed.c_str()); rmdir(root.c_str());
  if(ok)printf("lib=%u\n",unsigned(value)); else puts("lib: failed");
  return ok;
}
bool Owned() {
  int f[2]; if(pipe(f)) { puts("fdsan: no pipe"); return false; }
  auto t=android_fdsan_create_owner_tag(ANDROID_FDSAN_OWNER_TYPE_GENERIC_00,527);
  uint64_t initial=android_fdsan_get_owner_tag(f[0]);
  if(initial || !t) { printf("fdsan: new fd tagged=%d, tag made=%d\n",initial!=0,t!=0); close(f[0]); close(f[1]); return false; }
  android_fdsan_exchange_owner_tag(f[0],0,t);
  bool ok=android_fdsan_get_owner_tag(f[0])==t;
  unsigned char in=173,out=0; ok=ok&&write(f[1],&in,1)==1&&read(f[0],&out,1)==1;
  if(android_fdsan_close_with_tag(f[0],t)||close(f[1])) { puts("fdsan: close failed"); return false; }
  if(ok)printf("owned=%u\n",unsigned(out)); else puts("fdsan: wrong owner or byte");
  return ok;
}
}
int main(int argc,char** argv) {
  if(argc!=2)return 2;
  std::string s=argv[1];
  if(s=="cpu")return Cpu()?0:1;
  if(s=="fdsan")return Owned()?0:1;
  if(s=="linker") { if(!Alias("/system/bin/linker64","/system/bin/arm64/linker64"))return 1;
    puts("linker=183");return 0; }
  if(s=="lib"||s=="lib-mutant")return Library(s=="lib-mutant")?0:1;
  return 2;
}
