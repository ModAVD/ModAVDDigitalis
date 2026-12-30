/* SPDX-License-Identifier: Apache-2.0 */
static void d13_owned_fds(void) {
    int p[2];if(SYS(socketpair,1,1,0,p,0,0))finish(192);
    struct stat s={0};
    REC(fstat, 800, SYS(fstat,p[0],&s,0,0,0,0));
    REC(fstat, 801, s.st_mode & 0170000);
    close_fd(p[0]);close_fd(p[1]);open_pipe();
    REC(fstat, 802, SYS(fstat,pipefds[0],&s,0,0,0,0));
    REC(fstat, 803, s.st_mode & 0170000);
    int dst[2]={-1,-1};if(SYS(pipe2,dst,O_CLOEXEC,0,0,0,0))finish(193);
    char c=0;if(SYS(write,pipefds[1],"K",1,0,0,0)!=1)finish(194);
    REC(splice, 800, SYS(splice,pipefds[0],0,dst[1],0,1,0));
    REC(splice, 801, SYS(read,dst[0],&c,1,0,0,0));
    REC(splice, 802, c);
    close_fd(pipefds[0]);close_fd(pipefds[1]);close_fd(dst[0]);close_fd(dst[1]);
    long file=SYS(openat,AT_FDCWD,"d13-unlinked",O_CREAT|O_EXCL|O_RDWR,0600,0,0);
    if(file<0 || SYS(write,file,"gone",4,0,0,0)!=4 || SYS(unlinkat,AT_FDCWD,"d13-unlinked",0,0,0,0))finish(195);
    REC(fstat, 804, SYS(fstat,file,&s,0,0,0,0));
    REC(fstat, 805, s.st_nlink);
    REC(fstat, 806, s.st_size);
    long dupe=SYS(fcntl,file,F_DUPFD_CLOEXEC,48,0,0,0);
    if(dupe<0)finish(196);
    REC(close_range, 800, SYS(close_range,dupe,dupe,0,0,0,0));
    REC(close_range, 801, SYS(fcntl,dupe,F_GETFD,0,0,0,0));
    REC(close_range, 802, SYS(fcntl,file,F_GETFD,0,0,0,0));
    close_fd(file);
    long source=open_file();
    long out=SYS(openat,AT_FDCWD,"d13-copy",O_CREAT|O_EXCL|O_RDWR,0600,0,0);
    if(out<0)finish(197);
    int64_t ins=d13_negative?0:1,outs=2;char data2[4]={0};
    REC(copy_file_range, 800, SYS(copy_file_range,source,&ins,out,&outs,4,0));
    REC(copy_file_range, 801, ins);
    REC(copy_file_range, 802, outs);
    REC(copy_file_range, 803, SYS(pread64,out,data2,4,2,0,0));
    REC(copy_file_range, 804, little_value((unsigned char *)data2,4));
    close_fd(out);close_fd(source);
}

static void d13_timer_status(void) {
    struct {long interval_s,interval_us,value_s,value_us;} it={0,0,0,0}, old={-1,-1,-1,-1};
    REC(setitimer, 800, SYS(setitimer,0,&it,&old,0,0,0));
    REC(setitimer, 801, old.interval_s==0 && old.interval_us==0 && old.value_s==0 && old.value_us==0);
    d13_poison_output(&old,sizeof(old));
    REC(getitimer, 800, SYS(getitimer,0,&old,0,0,0,0));
    REC(getitimer, 801, old.interval_s==0 && old.interval_us==0 && old.value_s==0 && old.value_us==0);
    int id=-1234;
    REC(timer_create, 800, SYS(timer_create,1,0,&id,0,0,0));
    REC(timer_create, 801, id!=-1234);
    struct {struct __kernel_timespec interval,value;} timer={{-1,-1},{-1,-1}}, disarm={{0,0},{0,0}};
    REC(timer_gettime, 800, SYS(timer_gettime,id,&timer,0,0,0,0));
    REC(timer_gettime, 801, timer.interval.tv_sec==0 && timer.interval.tv_nsec==0 && timer.value.tv_sec==0 && timer.value.tv_nsec==0);
    d13_poison_output(&timer,sizeof(timer));
    REC(timer_settime, 800, SYS(timer_settime,id,0,&disarm,&timer,0,0));
    REC(timer_settime, 801, timer.interval.tv_sec==0 && timer.interval.tv_nsec==0 && timer.value.tv_sec==0 && timer.value.tv_nsec==0);
    REC(timer_getoverrun, 800, SYS(timer_getoverrun,id,0,0,0,0,0));
    REC(timer_delete, 800, SYS(timer_delete,id,0,0,0,0,0));
    REC(timer_delete, 801, SYS(timer_gettime,id,&timer,0,0,0,0));
    struct {uint64_t left;unsigned char bytes[8];uint64_t right;} rand={.left=MAGIC,.right=MAGIC};
    REC(getrandom, 800, SYS(getrandom,rand.bytes,8,0,0,0,0));
    REC(getrandom, 801, rand.left==MAGIC && rand.right==MAGIC);
    REC(getrandom, 802, little_value(rand.bytes,sizeof(rand.bytes))!=0);
    char name[16]={0};
    REC(prctl, 800, SYS(prctl,15,d13_negative?"D13-other":"d13-check",0,0,0,0));
    REC(prctl, 801, SYS(prctl,16,name,0,0,0,0));
    REC(prctl, 802, same_string(name,"d13-check"));
}

static void d13_owned_maps(void) {
    long source=d13_negative?SYS(openat,AT_FDCWD,"subdir/entry",O_RDONLY,0,0,0):open_file();unsigned long page=b4_pagesize();
    long mapping=SYS(mmap,0,page,1,2,source,0);
    if(mapping<0)finish(198);
    char alias[48]="/proc/"; char digits[24];unsigned count=0,pos=6;
    unsigned long pid=(unsigned long)SYS(getpid,0,0,0,0,0,0);
    do{digits[count++]=(char)('0'+pid%10);pid/=10;}while(pid && count<sizeof(digits));
    while(count)alias[pos++]=digits[--count];
    const char suffix[]="/maps";for(unsigned i=0;i<sizeof(suffix);++i)alias[pos++]=suffix[i];
    const char *names[]={"/proc/self/maps","/proc/thread-self/maps",alias};
    for(unsigned i=0;i<3;++i){
        long fd=SYS(openat,AT_FDCWD,names[i],O_RDONLY|O_CLOEXEC,0,0,0);
        if(fd<0)finish(199);
        const int match=d13_find_mapping(fd,(unsigned long)mapping);
        close_fd(fd);
        if(i==0){
    REC(openat, 800, match);
        }else if(i==1){
    REC(openat, 801, match);
        }
        if(i==2){ REC(openat, 802, match); }
    }
    if(SYS(munmap,mapping,page,0,0,0,0))finish(200);
    close_fd(source);
}

static void d13_process_events(void) {
    int signum=SIGUSR1;
    uint64_t bit=UINT64_C(1)<<(SIGUSR1-1), saved=0;
    if(SYS(rt_sigprocmask,0,&bit,&saved,8,0,0))finish(201);
    long self=SYS(getpid,0,0,0,0,0,0), tid=SYS(gettid,0,0,0,0,0,0);
    long sfd=SYS(signalfd4,-1,&bit,8,O_NONBLOCK|O_CLOEXEC,0,0);
    REC(signalfd4, 800, sfd>=0);
    REC(tkill, 800, SYS(tkill,tid,signum,0,0,0,0));
    struct signalfd_siginfo si={0};
    REC(signalfd4, 801, SYS(read,sfd,&si,sizeof(si),0,0,0));
    REC(signalfd4, 802, si.ssi_signo);
    REC(signalfd4, 803, si.ssi_pid==self);
    close_fd(sfd);
    if(SYS(rt_sigprocmask,2,&saved,0,8,0,0))finish(202);
    /* Child waits for a one-byte release on the private pipe. Pidfd cannot
       race with PID recycling and no signal is sent to another session. */
    open_pipe();
    long child=SYS(clone,SIGCHLD,0,0,0,0,0);
    if(child<0)finish(203);
    if(child==0){
        close_fd(pipefds[1]); char z=0;
        for(;;){
            long k=SYS(read,pipefds[0],&z,1,0,0,0);
            if(k==1)break;
            if(k!=-11 && k!=-4)finish(205);
            struct {int fd;short events,revents;} ready={pipefds[0],1,0};
            if(SYS(ppoll,&ready,1,0,0,8,0)<0)finish(206);
        }
        finish(z=='r'?23:24);
    }
    close_fd(pipefds[0]);
    long pfd=SYS(pidfd_open,child,0,0,0,0,0);
    REC(pidfd_open, 800, pfd>=0);
    REC(pidfd_send_signal, 800, SYS(pidfd_send_signal,pfd,0,0,0,0,0));
    REC(kill, 800, SYS(kill,child,0,0,0,0,0));
    if(SYS(write,pipefds[1],d13_negative?"x":"r",1,0,0,0)!=1)finish(207);
    close_fd(pipefds[1]);
    siginfo_t status={0};
    REC(waitid, 800, SYS(waitid,1,child,&status,4|0x1000000,0,0));
    REC(waitid, 801, status.si_signo==SIGCHLD && status.si_code==1 && status.si_pid==child && status.si_status==23);
    int code=-1;
    REC(wait4, 800, SYS(wait4,child,&code,0,0,0,0)==child);
    REC(wait4, 801, code);
    close_fd(pfd);
}

static void d13_messages(void) {
    int sock[2];if(SYS(socketpair,1,2,0,sock,0,0))finish(208);
    struct iov {void *base;unsigned long length;};
    struct message {void *name;unsigned namelen,pad;struct iov *iov;unsigned long count;void *control;unsigned long clen;int flags,pad2;};
    struct multi {struct message h;unsigned size,pad;};
    struct iov iv[2]={{(void *)"z",1},{(void *)(d13_negative?"ABX":"ABQ"),3}};
    struct multi m[2]={{{.iov=&iv[0],.count=1},0,0},{{.iov=&iv[1],.count=1},0,0}};
    _Static_assert(sizeof(struct multi)==64,"LP64 UDP multi ABI");
    REC(sendmmsg, 800, SYS(sendmmsg,sock[0],m,2,0,0,0));
    REC(sendmmsg, 801, m[0].size);
    REC(sendmmsg, 802, m[1].size);
    char a[4]={0},b[4]={0};
    iv[0].base=a;iv[0].length=4;iv[1].base=b;iv[1].length=4;
    m[0].size=m[1].size=99;
    REC(recvmmsg, 800, SYS(recvmmsg,sock[1],m,2,0x40,0,0));
    REC(recvmmsg, 801, m[0].size);
    REC(recvmmsg, 802, m[1].size);
    REC(recvmmsg, 803, a[0]);
    REC(recvmmsg, 804, little_value((const unsigned char *)b,3));
    close_fd(sock[0]);close_fd(sock[1]);
}

static void d13_file_lock_flags(void) {
    long fd=SYS(openat,AT_FDCWD,"fixture",O_RDWR,0,0,0);
    if(fd<0)finish(209);
    struct flock own={.l_type=F_WRLCK,.l_whence=0,.l_start=5,.l_len=d13_negative?2:3};
    if(SYS(fcntl,fd,F_OFD_SETLK,&own,0,0,0))finish(210);
    long second=SYS(openat,AT_FDCWD,"fixture",O_RDWR,0,0,0);
    if(second<0)finish(211);
    struct flock query={.l_type=F_WRLCK,.l_whence=0,.l_start=0,.l_len=0};
    if(SYS(fcntl,second,F_OFD_GETLK,&query,0,0,0))finish(212);
    REC(fcntl, 800, query.l_len);
    REC(fcntl, 801, query.l_pid);
    REC(fcntl, 802, query.l_start);
    REC(fcntl, 803, query.l_type);
    REC(fcntl, 804, query.l_whence);
    close_fd(fd);close_fd(second);
}

static void d13_local_flags(void) {
    int ep=(int)open_epoll();open_pipe();
    struct epoll_event e={.events=EPOLLIN|EPOLLEXCLUSIVE,.data=19}, out={0};
    REC(epoll_ctl, 800, SYS(epoll_ctl,ep,EPOLL_CTL_ADD,pipefds[0],&e,0,0));
    close_fd(ep);ep=(int)open_epoll();e.events=EPOLLOUT|EPOLLERR;e.data=23;
    REC(epoll_ctl, 801, SYS(epoll_ctl,ep,EPOLL_CTL_ADD,pipefds[1],&e,0,0));
    close_fd(pipefds[0]);
    if(SYS(epoll_pwait,ep,&out,1,0,0,8)!=1)finish(213);
    REC(epoll_pwait, 800, out.events & EPOLLERR);
    close_fd(pipefds[1]);close_fd(ep);
    int s[2];if(SYS(socketpair,1,1,0,s,0,0))finish(214);
    ep=(int)open_epoll();e.events=EPOLLIN|EPOLLRDHUP;e.data=21;
    REC(epoll_ctl, 802, SYS(epoll_ctl,ep,EPOLL_CTL_ADD,s[0],&e,0,0));
    if(SYS(shutdown,s[1],1,0,0,0,0))finish(215);
    if(SYS(epoll_pwait,ep,&out,1,0,0,8)!=1)finish(216);
    REC(epoll_pwait, 801, out.events & EPOLLRDHUP);
    close_fd(ep);ep=(int)open_epoll();e.events=EPOLLPRI;e.data=26;
    REC(epoll_ctl, 803, SYS(epoll_ctl,ep,EPOLL_CTL_ADD,s[0],&e,0,0));
    close_fd(ep); close_fd(s[0]);close_fd(s[1]);
    ep=(int)open_epoll();open_pipe();e.events=EPOLLHUP;
    REC(epoll_ctl, 804, SYS(epoll_ctl,ep,EPOLL_CTL_ADD,pipefds[0],&e,0,0));
    close_fd(pipefds[1]);
    REC(epoll_pwait, 802, SYS(epoll_pwait,ep,&out,1,0,0,0));
    close_fd(ep);close_fd(pipefds[0]);
    long file=open_file(); struct flock l={.l_type=F_WRLCK,.l_whence=0,.l_start=0,.l_len=1};
    close_fd(file);file=SYS(openat,AT_FDCWD,"fixture",O_RDWR,0,0,0);
    if(file<0)finish(217);
    REC(fcntl, 800, SYS(fcntl,file,F_SETLKW,&l,0,0,0));
    l.l_type=F_UNLCK;
    REC(fcntl, 801, SYS(fcntl,file,F_SETLKW,&l,0,0,0));
    long was=SYS(fcntl,file,F_GETFL,0,0,0,0);
    REC(fcntl, 802, SYS(fcntl,file,F_SETFL,was|O_DIRECTORY,0,0,0));
    REC(fcntl, 803, !!(SYS(fcntl,file,F_GETFL,0,0,0,0)&O_DIRECTORY));
    REC(fcntl, 804, SYS(fcntl,file,F_SETFL,was|O_LARGEFILE,0,0,0));
    REC(fcntl, 805, SYS(fcntl,file,F_GETFL,0,0,0,0)==was);
    close_fd(file);open_pipe();
    REC(fcntl, 806, SYS(fcntl,pipefds[0],F_SETFL,O_NONBLOCK|(d13_negative?0:FASYNC),0,0,0));
    REC(fcntl, 807, !!(SYS(fcntl,pipefds[0],F_GETFL,0,0,0,0)&FASYNC));
    close_fd(pipefds[0]);close_fd(pipefds[1]);
    struct stat s2={0};
    REC(newfstatat, 800, SYS(newfstatat,-1,"/dev/null",&s2,0,0,0));
    REC(newfstatat, 801, s2.st_mode&0170000);
    REC(newfstatat, 802, SYS(newfstatat,AT_FDCWD,"fixture",&s2,0x40000000,0,0));
    long d=SYS(openat,-1,"/dev/null",O_RDONLY,0,0,0);
    REC(openat, 800, d>=0);
    if(d>=0)close_fd(d);
    d=SYS(openat,AT_FDCWD,"fixture",O_RDONLY|O_LARGEFILE,0,0,0);
    REC(openat, 801, d>=0);
    if(d>=0)close_fd(d);
    d=SYS(openat,AT_FDCWD,"fixture",O_RDONLY|O_NOCTTY,0,0,0);
    REC(openat, 802, d>=0);
    if(d>=0)close_fd(d);
}

static void d13_process_affinity(void) {
    static unsigned long allowed[128];
    long n=SYS(sched_getaffinity,0,sizeof(allowed),allowed,0,0,0);
    REC(sched_getaffinity, 800, n>0 && n<=(long)sizeof(allowed));
    if(n<=0 || n>(long)sizeof(allowed))finish(218);
    unsigned long sum=0;for(unsigned i=0;i<sizeof(allowed)/sizeof(allowed[0]);++i)sum|=allowed[i];
    REC(sched_getaffinity, 801, sum!=0);
    REC(sched_setaffinity, 800, SYS(sched_setaffinity,0,n,allowed,0,0,0));
    static unsigned long again[128]; long nn=SYS(sched_getaffinity,0,sizeof(again),again,0,0,0);
    int equal=(n==nn);
    for(unsigned i=0;i<sizeof(allowed)/sizeof(allowed[0]);++i) if(allowed[i]!=again[i])equal=0;
    REC(sched_setaffinity, 801, equal);
    long priority=SYS(getpriority,0,0,0,0,0,0);
    if(priority<1||priority>40)finish(219);
    REC(setpriority, 800, SYS(setpriority,0,0,20-priority,0,0,0));
    REC(setpriority, 801, SYS(getpriority,0,0,0,0,0,0)==priority);
    struct {uint64_t soft,hard;} limit={0,0};
    if(SYS(getrlimit,7,&limit,0,0,0,0))finish(220);
    /* All descriptors, including observation stdout, are already open. */
    limit.soft=d13_negative?63:0;
    if(SYS(setrlimit,7,&limit,0,0,0,0))finish(221);
    int pair[2]={-1,-1};
    REC(pipe2, 800, SYS(pipe2,pair,O_CLOEXEC,0,0,0,0));
}

static void d13_private_data_pages(void) {
    unsigned long page=b4_pagesize();
    long a=SYS(mmap,0,page*2,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(a<0)finish(222);
    ((volatile unsigned char *)a)[0]=d13_negative?0x63:0x64;
    REC(mlock, 800, SYS(mlock,a,page,0,0,0,0));
    REC(munlock, 800, SYS(munlock,a,page,0,0,0,0));
    REC(munlock, 801, ((volatile unsigned char *)a)[0]);
    REC(mprotect, 800, SYS(mprotect,a,page-1,1,0,0,0));
    REC(mprotect, 801, ((volatile unsigned char *)a)[0]);
    REC(mprotect, 802, SYS(mprotect,a,page*2,3,0,0,0));
    ((volatile unsigned char *)a)[0]=0x13;((volatile unsigned char *)a)[page]=0x71;
    REC(mprotect, 803, ((volatile unsigned char *)a)[0]+((volatile unsigned char *)a)[page]);
    REC(mremap, 800, SYS(mremap,a,2*page,2*page,1,0,0)==a);
    long unmapped=SYS(munmap,a,2*page,0,0,0,0);if(unmapped)finish(223);
    long hint=SYS(mmap,a,page,3,MAP_ANONYMOUS|MAP_PRIVATE,-1,0);
    REC(mmap, 800, hint>=0 && !(hint&(page-1)));
    if(hint<0)finish(224);
    ((volatile unsigned char *)hint)[0]=81;
    REC(mmap, 801, ((volatile unsigned char *)hint)[0]);
    if(SYS(munmap,hint,page,0,0,0,0))finish(225);
    long base=SYS(brk,0,0,0,0,0,0);
    REC(brk, 800, base>0);
    REC(brk, 801, SYS(brk,base,0,0,0,0,0)==base);
}

static void d13_owned_signal_queue(void) {
    const int sig=SIGUSR1; uint64_t bit=UINT64_C(1)<<(SIGUSR1-1), prev=0;
    if(SYS(rt_sigprocmask,0,&bit,&prev,8,0,0))finish(226);
    long pid=SYS(getpid,0,0,0,0,0,0), tid=SYS(gettid,0,0,0,0,0,0);
    siginfo_t input={0},output={0}; input.si_signo=sig;input.si_code=-1;
    input.si_pid=(int)pid;input.si_uid=(unsigned)SYS(getuid,0,0,0,0,0,0);input.si_int=d13_negative?1340:0x539;
    REC(rt_sigqueueinfo, 800, SYS(rt_sigqueueinfo,pid,sig,&input,0,0,0));
    struct __kernel_timespec now={0,0};
    REC(rt_sigtimedwait, 800, SYS(rt_sigtimedwait,&bit,&output,&now,8,0,0));
    REC(rt_sigtimedwait, 801, output.si_int);
    REC(rt_sigtimedwait, 802, output.si_pid==pid && output.si_uid==input.si_uid && output.si_code==-1);
    input.si_int=0x1234;
    REC(rt_tgsigqueueinfo, 800, SYS(rt_tgsigqueueinfo,pid,tid,sig,&input,0,0));
    REC(rt_tgsigqueueinfo, 801, SYS(rt_sigtimedwait,&bit,&output,&now,8,0,0));
    REC(rt_tgsigqueueinfo, 802, output.si_int);
    REC(rt_tgsigqueueinfo, 803, output.si_pid==pid && output.si_code==-1);
    if(SYS(rt_sigprocmask,2,&prev,0,8,0,0))finish(227);
}

static void d13_vfork_exit(void) {
    long child=d13_vfork_child_exit(d13_negative?32:31);int code=-1;
    REC(clone, 800, child>0);
    if(child<=0)finish(228);
    REC(clone, 801, SYS(wait4,child,&code,0,0,0,0)==child);
    REC(clone, 802, code);
}
