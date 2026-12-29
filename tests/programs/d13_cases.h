/* SPDX-License-Identifier: Apache-2.0 */
/* Hosted native/guest ABI checks for disposable unprivileged processes. */
#include <linux/stat.h>
#include <linux/signalfd.h>
#include <linux/sysinfo.h>
struct d13_tms { long tms_utime, tms_stime, tms_cutime, tms_cstime; };
#include <linux/utsname.h>

struct d13_usage {
    struct {long tv_sec, tv_usec;} ru_utime, ru_stime;
    long ru_maxrss, ru_ixrss, ru_idrss, ru_isrss, ru_minflt, ru_majflt, ru_nswap;
    long ru_inblock, ru_oublock, ru_msgsnd, ru_msgrcv, ru_nsignals, ru_nvcsw, ru_nivcsw;
};
_Static_assert(sizeof(struct d13_usage)==144 && sizeof(struct d13_tms)==32,"AArch64 usage layouts");

static int d13_bounded(const char *text, unsigned size) {
    for(unsigned i=0;i<size;++i) if(!text[i]) return i!=0;
    return 0;
}

static int d13_hex(const char **cursor, unsigned long *value) {
    const char *p=*cursor; *value=0;
    while((*p>='0'&&*p<='9')||(*p>='a'&&*p<='f')){
        *value=*value*16+(*p<='9'?*p-'0':*p-'a'+10);++p;
    }
    if(p==*cursor)return 0;
    *cursor=p;return 1;
}

static int d13_mapping_line(const char *s,unsigned size,unsigned long target) {
    unsigned long low,high;
    if(!d13_hex(&s,&low)||*s++!='-'||!d13_hex(&s,&high)||*s++!=' ')return 0;
    if(target<low || target>=high)return 0;
    if(s[0]!='r'||s[1]!='-'||s[2]!='-'||s[3]!='p')return 0;
    (void)size;
    while(*s && *s!='/')++s;
    const char *leaf=s;
    for(;*s;++s)if(*s=='/')leaf=s+1;
    return same_string(leaf,"fixture");
}

static int d13_find_mapping(long fd,unsigned long target) {
    char chunk[1024],line[8192]; unsigned used=0;int longline=0,found=0;
    long n;
    while((n=SYS(read,fd,chunk,sizeof(chunk),0,0,0))>0){
        for(long i=0;i<n;++i){
            if(chunk[i]=='\n'){
                if(!longline){line[used]=0; found+=d13_mapping_line(line,used,target);}
                used=0;longline=0;
            }else if(used+1<sizeof(line))line[used++]=chunk[i];else longline=1;
        }
    }
    return n<0?-1:found;
}

/* This leaf immediately exits in the child and never reads/writes the
 * calling C stack there. The kernel wakes the parent on child exit. */
static int d13_negative;
extern long d13_vfork_child_exit(int child_code);
__asm__(".text\n"
        ".balign 4\n"
        ".type d13_vfork_child_exit,%function\n"
        "d13_vfork_child_exit:\n"
        "mov x5,x0\n"
        "mov x0,#0x4111\n" /* CLONE_VM | CLONE_VFORK | SIGCHLD */
        "mov x1,#0\nmov x2,#0\nmov x3,#0\nmov x4,#0\n"
        "mov x8,#220\nsvc #0\ncbnz x0,1f\n"
        "mov x0,x5\nmov x8,#93\nsvc #0\n"
        "1: ret\n.size d13_vfork_child_exit,.-d13_vfork_child_exit\n");

static volatile int d13_sigseen, d13_sigcount;
static void d13_saw_signal(int sig, siginfo_t *info, void *vp) {
    (void)info;(void)vp;
    d13_sigseen=sig; ++d13_sigcount;
}

static void d13_armed(long fd) {
    long mark=SYS(openat,AT_FDCWD,"d13-armed.tmp",O_WRONLY|O_CREAT|O_EXCL,0600,0,0);
    if(mark<0 || SYS(write,mark,&fd,sizeof(fd),0,0,0)!=(long)sizeof(fd)) finish(145);
    close_fd(mark);
    if(SYS(renameat,AT_FDCWD,"d13-armed.tmp",AT_FDCWD,"d13-armed",0,0)) finish(146);
}

/* Owned non-thread child: fresh aligned stack, one read-only TLS cookie.
 * The leaf has no C/live host stack dependency across clone. */
extern long d13_clone_tls(long flags, void *top, void *tls);
__asm__(".text\n.balign 4\n.type d13_clone_tls,%function\nd13_clone_tls:\n"
        "mov x5,x2\nmov x3,x2\nmov x2,#0\nmov x4,#0\nmov x8,#220\nsvc #0\n"
        "cbnz x0,1f\nmov x9,sp\ncmp x9,x1\nb.ne 2f\n"
        "mrs x6,tpidr_el0\ncmp x6,x5\nb.ne 2f\nldrb w7,[x6]\n"
        "cmp w7,#73\nb.ne 2f\nmov x0,#37\nb 3f\n"
        "2: mov x0,#38\n3: mov x8,#93\nsvc #0\n1: ret\n"
        ".size d13_clone_tls,.-d13_clone_tls\n");


static void d13_own_identity(void) {
    const long euid=SYS(geteuid,0,0,0,0,0,0), egid=SYS(getegid,0,0,0,0,0,0);
    REC(getuid, 800, SYS(getuid,0,0,0,0,0,0));
    REC(getgid, 800, SYS(getgid,0,0,0,0,0,0));
    REC(geteuid, 800, euid);
    REC(getegid, 800, egid);
    REC(getpgid, 800, SYS(getpgid,0,0,0,0,0,0));
    REC(getsid, 800, SYS(getsid,0,0,0,0,0,0));
    struct stat s={0};
    uint64_t alternate_gid=UINT64_MAX;
    long group_fd=SYS(openat,AT_FDCWD,"d13-owner-gid",O_RDONLY|O_CLOEXEC,0,0,0);
    if(group_fd<0 || SYS(read,group_fd,&alternate_gid,sizeof(alternate_gid),0,0,0)
                      !=(long)sizeof(alternate_gid) || alternate_gid>UINT32_MAX)finish(173);
    close_fd(group_fd);
    long fd=open_file();
    s.st_gid=UINT32_MAX;
    REC(fchown, 804, SYS(fstat,fd,&s,0,0,0,0));
    REC(fchown, 805, s.st_gid);
    REC(fchown, 800, SYS(fchown,fd,euid,alternate_gid,0,0,0));
    s.st_uid=UINT32_MAX;s.st_gid=UINT32_MAX;
    REC(fchown, 801, SYS(fstat,fd,&s,0,0,0,0));
    REC(fchown, 802, s.st_uid);
    REC(fchown, 803, s.st_gid);
    close_fd(fd);
    /* Restore the fixture's starting group. Without a distinct supplementary
       group these are same-group calls, never proof of a group transition. */
    REC(fchownat, 800, SYS(fchownat,AT_FDCWD,"fixture",euid,egid,0,0));
    s.st_uid=UINT32_MAX;s.st_gid=UINT32_MAX;
    REC(fchownat, 801, SYS(newfstatat,AT_FDCWD,"fixture",&s,0,0,0));
    REC(fchownat, 802, s.st_uid);
    REC(fchownat, 803, s.st_gid);
    REC(mknodat, 800, SYS(mknodat,AT_FDCWD,"d13-fifo",0010600,0,0,0));
    REC(mknodat, 801, SYS(newfstatat,AT_FDCWD,"d13-fifo",&s,0,0,0));
    REC(mknodat, 802, s.st_mode & 0170000);
    struct {uint64_t soft,hard;} limit={0,0}, saved={0,0};
    REC(setrlimit, 800, SYS(getrlimit,7,&saved,0,0,0,0));
    if(saved.soft<64) finish(174);
    limit.soft=63; limit.hard=saved.hard;
    REC(setrlimit, 801, SYS(setrlimit,7,&limit,0,0,0,0));
    limit.soft=0;limit.hard=0;
    REC(setrlimit, 802, SYS(getrlimit,7,&limit,0,0,0,0));
    REC(setrlimit, 803, limit.soft);
    REC(setrlimit, 804, limit.hard==saved.hard);
    REC(setrlimit, 805, SYS(setrlimit,7,&saved,0,0,0,0));
    int pri=d13_negative?1:0;
    REC(sched_setscheduler, 800, SYS(sched_setscheduler,0,0,&pri,0,0,0));
    REC(sched_setscheduler, 801, SYS(sched_getscheduler,0,0,0,0,0,0));
    REC(sched_setparam, 800, SYS(sched_setparam,0,&pri,0,0,0,0));
    pri=-1;
    REC(sched_setparam, 801, SYS(sched_getparam,0,&pri,0,0,0,0));
    REC(sched_setparam, 802, pri);
}

/* A successful call must replace these bytes, not just return zero.
 * Volatile byte stores keep the freestanding fixture independent of libc. */
static void d13_poison_output(void *output, unsigned long bytes) {
    volatile unsigned char *p=output;
    for(unsigned long i=0;i<bytes;++i) p[i]=0xff;
}

static void d13_usage_layout(void) {
    struct {uint64_t pre;struct d13_usage d;uint64_t post;} ru={.pre=MAGIC,.post=MAGIC};
    d13_poison_output(&ru.d,sizeof(ru.d));
    REC(getrusage, 800, SYS(getrusage,d13_negative?99:0,&ru.d,0,0,0,0));
    REC(getrusage, 801, ru.pre==MAGIC && ru.post==MAGIC);
    REC(getrusage, 802, ru.d.ru_utime.tv_sec>=0 && ru.d.ru_utime.tv_usec>=0 && ru.d.ru_utime.tv_usec<1000000);
    REC(getrusage, 803, ru.d.ru_stime.tv_sec>=0 && ru.d.ru_stime.tv_usec>=0 && ru.d.ru_stime.tv_usec<1000000);
    REC(getrusage, 804, ru.d.ru_majflt>=0 && ru.d.ru_minflt>=0 && ru.d.ru_nvcsw>=0 && ru.d.ru_nivcsw>=0);
    static struct {uint64_t pre; struct d13_tms d;uint64_t post;} ticks={.pre=MAGIC,.post=MAGIC};
    d13_poison_output(&ticks.d,sizeof(ticks.d));
    REC(times, 800, SYS(times,&ticks.d,0,0,0,0,0)>=0);
    REC(times, 801, ticks.pre==MAGIC && ticks.post==MAGIC);
    REC(times, 802, ticks.d.tms_utime>=0 && ticks.d.tms_stime>=0 && ticks.d.tms_cutime>=0 && ticks.d.tms_cstime>=0);
    static struct {uint64_t pre;struct sysinfo d;uint64_t post;} info={.pre=MAGIC,.post=MAGIC};
    REC(sysinfo, 800, SYS(sysinfo,&info.d,0,0,0,0,0));
    REC(sysinfo, 801, info.pre==MAGIC && info.post==MAGIC);
    REC(sysinfo, 802, info.d.uptime>0 && info.d.totalram>0 && info.d.mem_unit>0 && info.d.freeram<=info.d.totalram);
    static struct {uint64_t pre;struct new_utsname d;uint64_t post;} uts={.pre=MAGIC,.post=MAGIC};
    REC(uname, 800, SYS(uname,&uts.d,0,0,0,0,0));
    REC(uname, 801, uts.pre==MAGIC && uts.post==MAGIC);
    REC(uname, 802, same_string(uts.d.sysname,"Linux"));
    REC(uname, 803, d13_bounded(uts.d.release,65) && d13_bounded(uts.d.machine,65) && d13_bounded(uts.d.version,65));
}

static void d13_clock_signal(void) {
    struct __kernel_timespec a={-1,-1}, b={-1,-1}, delay={0,1000000};
    uint64_t before=b8_monotonic_ns();
    REC(nanosleep, 800, SYS(nanosleep,&delay,0,0,0,0,0));
    REC(nanosleep, 801, b8_monotonic_ns()-before>=1000000);
    before=b8_monotonic_ns();
    REC(clock_nanosleep, 800, SYS(clock_nanosleep,1,0,&delay,0,0,0));
    REC(clock_nanosleep, 801, b8_monotonic_ns()-before>=1000000);
    REC(clock_gettime, 800, SYS(clock_gettime,3,&a,0,0,0,0));
    REC(clock_gettime, 801, a.tv_sec>=0 && a.tv_nsec>=0 && a.tv_nsec<1000000000);
    REC(clock_gettime, 802, SYS(clock_gettime,2,&b,0,0,0,0));
    REC(clock_gettime, 803, b.tv_sec>=0 && b.tv_nsec>=0 && b.tv_nsec<1000000000);
    REC(clock_gettime, 804, SYS(clock_gettime,0x7fffffff,&a,0,0,0,0));
    REC(kill, 800, SYS(kill,d13_negative?2147483647:SYS(getpid,0,0,0,0,0,0),0,0,0,0,0));
    /* Linux reserves fewer than INT_MAX task IDs, including on 64-bit kernels. */
    REC(kill, 801, SYS(kill,2147483647,0,0,0,0,0));
    REC(tgkill, 800, SYS(tgkill,SYS(getpid,0,0,0,0,0,0),2147483647,0,0,0,0));
    REC(tgkill, 801, SYS(tgkill,SYS(getpid,0,0,0,0,0,0),0,0,0,0,0));
    REC(tgkill, 802, SYS(tgkill,0,SYS(gettid,0,0,0,0,0,0),0,0,0,0));
}

static void d13_local_sockets(void) {
    int p[2]={-1,-1};
    if(SYS(socketpair,1,1,0,p,0,0)) finish(175);
    unsigned char value=0;
    REC(sendto, 800, SYS(sendto,p[0],d13_negative?"Q":"G",1,0,0,0));
    REC(recvfrom, 800, SYS(recvfrom,p[1],&value,1,0,0,0));
    REC(recvfrom, 801, value);
    int yes=1, got=-1;unsigned len=4;
    REC(setsockopt, 800, SYS(setsockopt,p[0],1,9,&yes,4,0));
    REC(setsockopt, 801, SYS(getsockopt,p[0],1,9,&got,&len,0));
    REC(setsockopt, 802, got);
    REC(setsockopt, 803, len);
    struct d13_iov {void *base;unsigned long len;} sendvec[2]={{(void *)"AB",2},{(void *)"q",1}};
    struct d13_msg {void *name;unsigned namelen;unsigned pad;struct d13_iov *iov;unsigned long n;void *control;unsigned long controllen;int flags;int tail;} msg={.iov=sendvec,.n=2};
    _Static_assert(sizeof(msg)==56,"Linux LP64 message ABI");
    REC(sendmsg, 800, SYS(sendmsg,p[0],&msg,0,0,0,0));
    char r0[2]={0},r1[2]={0};struct d13_iov recvvec[2]={{r0,1},{r1,2}};msg.iov=recvvec;
    REC(recvmsg, 800, SYS(recvmsg,p[1],&msg,0,0,0,0));
    REC(recvmsg, 801, r0[0]);
    REC(recvmsg, 802, little_value((const unsigned char *)r1,2));
    REC(shutdown, 800, SYS(shutdown,p[0],1,0,0,0,0));
    REC(shutdown, 801, SYS(recvfrom,p[1],&value,1,0,0,0));
    close_fd(p[0]);close_fd(p[1]);
    /* Entire exchange stays on 127.0.0.1 with a kernel-chosen ephemeral port. */
    struct d13_addr {uint16_t family,port;uint8_t ip[4],padding[8];} addr={.family=2,.ip={127,0,0,1}},peer={0},own={0};
    long listener=SYS(socket,2,1|O_CLOEXEC,0,0,0,0);
    REC(socket, 800, listener>=0);
    if(listener<0)finish(176);
    REC(bind, 800, SYS(bind,listener,&addr,sizeof(addr),0,0,0));
    len=sizeof(addr);
    REC(getsockname, 800, SYS(getsockname,listener,&addr,&len,0,0,0));
    REC(getsockname, 801, len);
    REC(getsockname, 802, addr.family);
    REC(getsockname, 803, little_value(addr.ip,4));
    REC(getsockname, 804, addr.port!=0);
    REC(listen, 800, SYS(listen,listener,2,0,0,0,0));
    for(int i=0;i<2;++i){
        long client=SYS(socket,2,1|O_CLOEXEC,0,0,0,0);
        if(client<0)finish(177);
        long rc=SYS(connect,client,&addr,sizeof(addr),0,0,0);
        if(i==0){
    REC(connect, 800, rc);
        }
        if(rc<0)finish(178);
        len=sizeof(peer);
        long accepted=i?SYS(accept4,listener,&peer,&len,O_CLOEXEC|O_NONBLOCK,0,0):SYS(accept,listener,&peer,&len,0,0,0);
        if(!i){
    REC(accept, 800, accepted>=0);
    REC(accept, 801, peer.family==2 && peer.port!=0 && little_value(peer.ip,4)==16777343);
        }else{
    REC(accept4, 800, accepted>=0);
    REC(accept4, 801, SYS(fcntl,accepted,F_GETFD,0,0,0,0));
    REC(accept4, 802, !!(SYS(fcntl,accepted,F_GETFL,0,0,0,0)&O_NONBLOCK));
        }
        if(accepted<0)finish(179);
        if(i==0){len=sizeof(own);
    REC(getpeername, 800, SYS(getpeername,client,&own,&len,0,0,0));
    REC(getpeername, 801, len==sizeof(own) && own.family==2 && own.port==addr.port && little_value(own.ip,4)==16777343);
        }
        if(!i){
            int ep=(int)open_epoll();
            struct epoll_event interest={.events=EPOLLPRI,.data=0x508}, found={0};
            if(SYS(epoll_ctl,ep,EPOLL_CTL_ADD,accepted,&interest,0,0))finish(156);
            if(SYS(sendto,client,"P",1,1,0,0)!=1)finish(157); /* MSG_OOB, own TCP loopback */
            REC(epoll_pwait, 850, SYS(epoll_pwait,ep,&found,1,5000,0,8));
            REC(epoll_pwait, 851, found.events);
            REC(epoll_pwait, 852, found.data);
            char urgent=0;
            REC(epoll_pwait, 853, SYS(recvfrom,accepted,&urgent,1,1,0,0));
            REC(epoll_pwait, 854, urgent);
            close_fd(ep);
        }
        close_fd(accepted);close_fd(client);
    }
    close_fd(listener);
}

static void d13_file_metadata(void) {
    long fd=open_file(); struct statx sx={0};
    REC(statx, 800, SYS(statx,AT_FDCWD,"fixture",0,STATX_TYPE|STATX_MODE|STATX_SIZE,&sx,0));
    REC(statx, 801, sx.stx_mask&(STATX_TYPE|STATX_MODE|STATX_SIZE));
    REC(statx, 802, sx.stx_mode);
    REC(statx, 803, sx.stx_size);
    struct {long type,bsize;uint64_t blocks,bfree,bavail,files,ffree;int32_t fsid[2];long namelen,frsize,flags,spare[4];} a={0},b={0};
    REC(statfs, 800, SYS(statfs,"fixture",&a,0,0,0,0));
    REC(statfs, 801, a.bsize>0 && a.frsize>0 && a.blocks>=a.bfree && a.bfree>=a.bavail && a.files>=a.ffree);
    REC(fstatfs, 800, SYS(fstatfs,fd,&b,0,0,0,0));
    REC(fstatfs, 801, b.type==a.type && b.bsize==a.bsize && b.frsize==a.frsize && b.fsid[0]==a.fsid[0] && b.fsid[1]==a.fsid[1]);
    char b1[4]={0};
    REC(fsetxattr, 800, SYS(fsetxattr,fd,"user.d13","xr",2,0,0));
    REC(fgetxattr, 800, SYS(fgetxattr,fd,"user.d13",b1,4,0,0));
    REC(fgetxattr, 801, little_value((unsigned char *)b1,2));
    REC(setxattr, 800, SYS(setxattr,"fixture","user.d13","Abc",3,0,0));
    REC(getxattr, 800, SYS(getxattr,"fixture","user.d13",b1,4,0,0));
    REC(getxattr, 801, little_value((unsigned char *)b1,3));
    REC(flock, 800, SYS(flock,fd,2|4,0,0,0,0));
    REC(flock, 801, SYS(flock,fd,8,0,0,0,0));
    struct __kernel_timespec ts[2]={{1600000000,d13_negative?2345:1234},{1600000003,987}};
    REC(utimensat, 800, SYS(utimensat,AT_FDCWD,"fixture",ts,0,0,0));
    struct stat s={0};
    REC(utimensat, 801, SYS(fstat,fd,&s,0,0,0,0));
    REC(utimensat, 802, s.st_atime);
    REC(utimensat, 803, s.st_atime_nsec);
    REC(utimensat, 804, s.st_mtime);
    REC(utimensat, 805, s.st_mtime_nsec);
    close_fd(fd);
}

static void d13_event_flags(void) {
    int ep=(int)open_epoll();open_pipe();
    struct epoll_event ev={.events=EPOLLIN|EPOLLET,.data=d13_negative?0x456:0x789}, out={0};
    REC(epoll_ctl, 800, SYS(epoll_ctl,ep,EPOLL_CTL_ADD,pipefds[0],&ev,0,0));
    if(SYS(write,pipefds[1],"Z",1,0,0,0)!=1)finish(180);
    REC(epoll_pwait, 800, SYS(epoll_pwait,ep,&out,1,0,0,8));
    REC(epoll_pwait, 801, out.events);
    REC(epoll_pwait, 802, out.data);
    REC(epoll_pwait, 803, SYS(epoll_pwait,ep,&out,1,0,0,8));
    REC(epoll_ctl, 801, SYS(epoll_ctl,ep,EPOLL_CTL_DEL,pipefds[0],&ev,0,0));
    ev.events=EPOLLIN|EPOLLONESHOT;ev.data=0x123;
    REC(epoll_ctl, 802, SYS(epoll_ctl,ep,EPOLL_CTL_ADD,pipefds[0],&ev,0,0));
    REC(epoll_pwait, 804, SYS(epoll_pwait,ep,&out,1,0,0,8));
    REC(epoll_pwait, 805, out.data);
    REC(epoll_pwait, 806, SYS(epoll_pwait,ep,&out,1,0,0,8));
    if(SYS(epoll_ctl,ep,EPOLL_CTL_MOD,pipefds[0],&ev,0,0))finish(181);
    REC(epoll_pwait, 807, SYS(epoll_pwait,ep,&out,1,0,0,8));
    if(SYS(epoll_ctl,ep,EPOLL_CTL_DEL,pipefds[0],0,0,0))finish(182);
    ev.events=EPOLLOUT;
    REC(epoll_ctl, 803, SYS(epoll_ctl,ep,EPOLL_CTL_ADD,pipefds[1],&ev,0,0));
    REC(epoll_pwait, 808, SYS(epoll_pwait,ep,&out,1,0,0,8));
    REC(epoll_pwait, 809, out.events);
    if(SYS(epoll_ctl,ep,EPOLL_CTL_DEL,pipefds[1],0,0,0))finish(183);
    ev.events=EPOLLIN;
    REC(epoll_ctl, 804, SYS(epoll_ctl,ep,EPOLL_CTL_MOD,pipefds[0],&ev,0,0));
    REC(epoll_ctl, 805, SYS(epoll_ctl,ep,EPOLL_CTL_DEL,-1,0,0,0));
    REC(epoll_pwait, 810, SYS(epoll_pwait,-1,&out,1,0,0,8));
    long file=open_file();
    REC(epoll_ctl, 806, SYS(epoll_ctl,ep,EPOLL_CTL_ADD,file,&ev,0,0));
    close_fd(file);unsigned char z=0;
    if(SYS(read,pipefds[0],&z,1,0,0,0)!=1 || z!='Z')finish(184);
    uint64_t before=b8_monotonic_ns();
    REC(epoll_pwait, 811, SYS(epoll_pwait,ep,&out,1,2,0,8));
    REC(epoll_pwait, 812, b8_monotonic_ns()-before>=2000000);
    if(SYS(epoll_ctl,ep,EPOLL_CTL_ADD,pipefds[0],&ev,0,0))finish(185);
    close_fd(pipefds[1]);
    REC(epoll_pwait, 813, SYS(epoll_pwait,ep,&out,1,-1,0,8));
    REC(epoll_pwait, 814, out.events);
    close_fd(pipefds[0]);close_fd(ep);
}

static void d13_file_events(void) {
    open_pipe(); int n=-1; char bytes[8]={0};
    int count=d13_negative?3:4;
    if(SYS(write,pipefds[1],"data",count,0,0,0)!=count)finish(186);
    REC(ioctl, 800, SYS(ioctl,pipefds[0],0x541b,&n,0,0,0));
    REC(ioctl, 801, n);
    long fd=SYS(inotify_init1,O_NONBLOCK|O_CLOEXEC,0,0,0,0,0);
    REC(inotify_init1, 800, fd>=0);
    REC(inotify_init1, 801, SYS(fcntl,fd,F_GETFD,0,0,0,0));
    REC(inotify_init1, 802, !!(SYS(fcntl,fd,F_GETFL,0,0,0,0)&O_NONBLOCK));
    long watch=SYS(inotify_add_watch,fd,"fixture",0x20,0,0,0);
    REC(inotify_add_watch, 800, watch>=0);
    if(watch<0)finish(187);
    long ff=open_file();close_fd(ff);
    struct {int wd;uint32_t mask,cookie,len;} event={0};
    REC(inotify_add_watch, 801, SYS(read,fd,&event,sizeof(event),0,0,0));
    REC(inotify_add_watch, 802, event.wd==watch && event.mask==0x20 && event.len==0);
    REC(inotify_rm_watch, 800, SYS(inotify_rm_watch,fd,watch,0,0,0,0));
    REC(inotify_rm_watch, 801, SYS(read,fd,&event,sizeof(event),0,0,0));
    REC(inotify_rm_watch, 802, event.wd==watch && event.mask==0x8000 && event.len==0);
    close_fd(fd);close_fd(pipefds[0]);close_fd(pipefds[1]);open_pipe();
    long src=open_file();
    REC(sendfile, 800, SYS(sendfile,pipefds[1],src,0,5,0,0));
    REC(sendfile, 801, SYS(read,pipefds[0],bytes,5,0,0,0));
    REC(sendfile, 802, little_value((const unsigned char *)bytes,5));
    close_fd(src);close_fd(pipefds[0]);close_fd(pipefds[1]);
}

static void d13_mapped_data(void) {
    /* Reserve two pages belonging solely to this process. No executable
       mapping, guest instruction changes or concurrent accesses here. */
    const unsigned long page=b4_pagesize(), anon_private=0x22;
    long region=SYS(mmap,0,2*page,3,anon_private,-1,0);
    if(region<0 || (region&(page-1))) finish(188);
    volatile unsigned char *p=(volatile unsigned char *)region;
    p[0]=18;p[page]=d13_negative?62:52;
    long same=SYS(mmap,region,page,3,anon_private|0x10,-1,0);
    REC(mmap, 800, same==region);
    if(same!=region)finish(189);
    REC(mmap, 801, p[0]);
    REC(mmap, 802, p[page]);
    p[0]=0x5a;
    REC(mmap, 803, SYS(mmap,region,page,3,anon_private|0x100000,-1,0));
    REC(mmap, 804, p[0]);
    long moved=SYS(mremap,region,page,page,3,region+page,0);
    REC(mremap, 800, moved==region+(long)page);
    if(moved!=region+(long)page)finish(190);
    REC(mremap, 801, p[page]);
    if(SYS(munmap,region+page,page,0,0,0,0)!=0)finish(191);
}

#include "d13_more_cases.h"
#include "d13_process_cases.h"

static void d13_named_case(const char *arg) {
    if(arg[0]=='n'&&arg[1]=='e'&&arg[2]=='g'&&arg[3]=='-'){d13_negative=1;arg+=4;}
    if(same_string(arg,"d13-own-identity")) d13_own_identity();
    else if(same_string(arg,"d13-usage-layout")) d13_usage_layout();
    else if(same_string(arg,"d13-clock-signal")) d13_clock_signal();
    else if(same_string(arg,"d13-local-sockets")) d13_local_sockets();
    else if(same_string(arg,"d13-file-metadata")) d13_file_metadata();
    else if(same_string(arg,"d13-event-flags")) d13_event_flags();
    else if(same_string(arg,"d13-file-events")) d13_file_events();
    else if(same_string(arg,"d13-mapped-data")) d13_mapped_data();
    else if(same_string(arg,"d13-owned-fds")) d13_owned_fds();
    else if(same_string(arg,"d13-timer-status")) d13_timer_status();
    else if(same_string(arg,"d13-owned-maps")) d13_owned_maps();
    else if(same_string(arg,"d13-process-events")) d13_process_events();
    else if(same_string(arg,"d13-messages")) d13_messages();
    else if(same_string(arg,"d13-file-lock-flags")) d13_file_lock_flags();
    else if(same_string(arg,"d13-local-flags")) d13_local_flags();
    else if(same_string(arg,"d13-process-affinity")) d13_process_affinity();
    else if(same_string(arg,"d13-private-data-pages")) d13_private_data_pages();
    else if(same_string(arg,"d13-owned-signal-queue")) d13_owned_signal_queue();
    else if(same_string(arg,"d13-vfork-exit")) d13_vfork_exit();
    else if(same_string(arg,"d13-owned-lifecycle")) d13_owned_lifecycle();
    else if(same_string(arg,"d13-owned-limits")) d13_owned_limits();
    else if(same_string(arg,"d13-file-content")) d13_file_content();
    else if(same_string(arg,"d13-page-shapes")) d13_page_shapes();
    else if(same_string(arg,"d13-child-observations")) d13_child_observations();
    else if(same_string(arg,"d13-owned-lock-peer")) d13_owned_lock_peer();
    else if(same_string(arg,"d13-wait-epoll")) d13_wait_epoll();
    else if(same_string(arg,"d13-wait-suspend")) d13_wait_suspend();
    else if(same_string(arg,"d13-plain-path-and-pipe")) d13_plain_path_and_pipe();
    else if(same_string(arg,"d13-owned-tls")) d13_owned_tls();
    else if(same_string(arg,"d13-child-signal")) d13_child_signal();
    else return;
    finish(EXIT_STATUS);
}
