/* SPDX-License-Identifier: Apache-2.0 */
static void d13_owned_lifecycle(void) {
    /* This process starts a fresh session in the existing test runner. */
    long pid=SYS(getpid,0,0,0,0,0,0);
    if(pid<=0)finish(229);
    long child=SYS(clone,SIGCHLD,0,0,0,0,0);
    if(child==0){
        long my=SYS(getpid,0,0,0,0,0,0);
        long sid=(d13_negative?SYS(getsid,0,0,0,0,0,0):SYS(setsid,0,0,0,0,0,0));
    REC(setsid, 800, sid==my);
    REC(setsid, 801, SYS(getsid,0,0,0,0,0,0)==my && SYS(getpgid,0,0,0,0,0,0)==my);
        finish(11);
    }
    int code=-1;
    if(child<0 || SYS(wait4,child,&code,0,0,0,0)!=child || code!=(11<<8))finish(230);
    child=SYS(clone,SIGCHLD,0,0,0,0,0);
    if(child==0){
        long my=SYS(getpid,0,0,0,0,0,0);
    REC(setpgid, 800, SYS(setpgid,0,0,0,0,0,0));
    REC(setpgid, 801, SYS(getpgid,0,0,0,0,0,0)==my);
    REC(kill, 800, SYS(kill,-my,0,0,0,0,0));
        finish(12);
    }
    if(child<0 || SYS(wait4,child,&code,0,0,0,0)!=child || code!=(12<<8))finish(231);
    /* There is exactly one thread; registration lasts only until the
       private child exits; no foreign memory or threads are involved. */
    child=SYS(clone,SIGCHLD,0,0,0,0,0);
    if(child==0){
        static int own_tid_word;
        long me=SYS(gettid,0,0,0,0,0,0);
    REC(set_tid_address, 800, SYS(set_tid_address,&own_tid_word,0,0,0,0,0)==me);
        static struct robust_list_head head;
        head.list.next=&head.list;head.futex_offset=0;head.list_op_pending=0;
    REC(set_robust_list, 800, SYS(set_robust_list,&head,sizeof(head),0,0,0,0));
        struct robust_list_head *ptr=0; unsigned long len=0;
    REC(get_robust_list, 800, SYS(get_robust_list,0,&ptr,&len,0,0,0));
    REC(get_robust_list, 801, ptr==&head && len==sizeof(head));
        finish(13);
    }
    if(child<0 || SYS(wait4,child,&code,0,0,0,0)!=child || code!=(13<<8))finish(232);
}

static void d13_owned_limits(void) {
    int signum=SIGUSR1;
    struct sigaction action2={0}, before={0}, after={0};
    if(SYS(rt_sigaction,SIGUSR1,0,&before,8,0,0))finish(233);
    action2.sa_handler=SIG_DFL;action2.sa_flags=d13_negative?0:0x4;
    REC(rt_sigaction, 800, SYS(rt_sigaction,SIGUSR1,&action2,0,8,0,0));
    REC(rt_sigaction, 801, SYS(rt_sigaction,SIGUSR1,0,&after,8,0,0));
    REC(rt_sigaction, 802, after.sa_handler==SIG_DFL && !!(after.sa_flags & 4));
    REC(rt_sigaction, 803, SYS(rt_sigaction,65,&action2,0,8,0,0));
    REC(rt_sigaction, 804, SYS(rt_sigaction,signum,&before,0,7,0,0));
    REC(rt_sigaction, 805, SYS(rt_sigaction,signum,0,&after,8,0,0));
    REC(rt_sigaction, 806, after.sa_handler==SIG_DFL && !!(after.sa_flags & 4));
    if(SYS(rt_sigaction,SIGUSR1,&before,0,8,0,0))finish(234);
    action2.sa_handler=SIG_DFL;action2.sa_flags=1;
    REC(rt_sigaction, 807, SYS(rt_sigaction,SIGCHLD,&action2,&before,8,0,0));
    REC(rt_sigaction, 808, SYS(rt_sigaction,SIGCHLD,0,&after,8,0,0));
    REC(rt_sigaction, 809, !!(after.sa_flags&1));
    if(SYS(rt_sigaction,SIGCHLD,&before,0,8,0,0))finish(235);
    long pid=SYS(getpid,0,0,0,0,0,0);long tid=SYS(gettid,0,0,0,0,0,0);
    REC(tgkill, 800, SYS(tgkill,2147483647,tid,0,0,0,0));
    if(pid<=0)finish(236);
    struct __kernel_timespec a={0,0};
    REC(clock_gettime, 800, SYS(clock_gettime,11,&a,0,0,0,0));
    REC(clock_gettime, 801, a.tv_sec);
    REC(clock_gettime, 802, a.tv_nsec);
    long support=SYS(membarrier,0,0,0,0,0,0);
    REC(membarrier, 800, support>=0 && (!(support&16) || (support&8)));
}

static void d13_file_content(void) {
    struct {uint64_t flags,mode,resolve;} how={O_RDONLY,0,0};
    /* Plain existing fixture only; no confinement, symlinks or special paths. */
    long fd=SYS(openat2,AT_FDCWD,"fixture",&how,sizeof(how),0,0);
    REC(openat2, 800, fd>=0);
    char v[3]={0};
    REC(openat2, 801, SYS(read,fd,v,d13_negative?2:3,0,0,0));
    REC(openat2, 802, little_value((const unsigned char *)v,3));
    if(fd>=0)close_fd(fd);
    fd=SYS(openat,AT_FDCWD,"/proc/self/maps",O_RDONLY|O_CLOEXEC,0,0,0);
    if(fd<0)finish(237);
    struct stat s={0};
    REC(fstat, 800, SYS(fstat,fd,&s,0,0,0,0));
    REC(close, 800, SYS(close,fd,0,0,0,0,0));
    long named=SYS(openat,AT_FDCWD,"fixture",O_RDONLY,0,0,0);
    /* Force this descriptor number to refer to the regular file, even when
       the kernel or guest needs another handle internally. */
    if(named<0)finish(238);
    if(named!=fd && SYS(dup3,named,fd,0,0,0,0)!=fd)finish(239);
    s.st_size=-1;
    REC(fstat, 801, SYS(fstat,fd,&s,0,0,0,0));
    REC(close, 801, s.st_size);
    close_fd(fd);if(named!=fd)close_fd(named);
    long pers=SYS(personality,0xffffffffU,0,0,0,0,0);
    REC(personality, 800, pers>=0 && SYS(personality,0xffffffffU,0,0,0,0,0)==pers);
}

static void d13_page_shapes(void) {
    unsigned long ps=b4_pagesize();
    long a=SYS(mmap,0,3*ps,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(a<0)finish(240);
    volatile unsigned char *p=(volatile unsigned char *)a;
    p[0]=d13_negative?0x21:0x20;p[ps]=0x40;p[2*ps]=0x60;
    if(SYS(mprotect,a+ps,ps,1,0,0,0))finish(241);
    REC(mremap, 800, SYS(mremap,a,ps,2*ps,0,0,0));
    REC(mremap, 801, p[0]+p[ps]+p[2*ps]);
    if(SYS(munmap,a+ps,ps,0,0,0,0))finish(242);
    REC(mprotect, 800, SYS(mprotect,a+ps,ps,1,0,0,0));
    REC(mprotect, 801, p[0]+p[2*ps]);
    if(SYS(munmap,a,ps,0,0,0,0) || SYS(munmap,a+2*ps,ps,0,0,0,0))finish(243);
    a=SYS(mmap,0,ps,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(a<0)finish(244);
    p=(volatile unsigned char *)a;p[0]=0x42;
    long dst=SYS(mremap,a,ps,ps,1|4,0,0);
    REC(mremap, 802, dst>=0 && dst!=a);
    if(dst<0)finish(245);
    REC(mremap, 803, ((volatile unsigned char *)dst)[0]);
    REC(mremap, 804, p[0]);
    if(SYS(munmap,dst,ps,0,0,0,0) || SYS(munmap,a,ps,0,0,0,0))finish(246);
}

static void d13_child_observations(void) {
    int pfd=-1; long c=SYS(clone,SIGCHLD|0x1000,0,&pfd,0,0,0);
    if(c==0)finish(d13_negative?31:30);
    REC(clone, 800, c>0 && pfd>=0);
    if(c<1 || pfd<0)finish(247);
    int status=0;
    REC(clone, 801, SYS(wait4,c,&status,0,0,0,0)==c && status==(30<<8));
    close_fd(pfd);
    long child=SYS(clone,SIGCHLD,0,0,0,0,0);
    if(child==0){
        uint64_t bit=UINT64_C(1)<<(SIGUSR1-1), prev=0, pending=0;
        if(SYS(rt_sigprocmask,0,&bit,&prev,8,0,0))finish(248);
        long my=SYS(getpid,0,0,0,0,0,0);
        if(SYS(kill,my,SIGUSR1,0,0,0,0))finish(249);
        if(SYS(rt_sigpending,&pending,8,0,0,0,0)!=0 || !(pending&bit))finish(250);
        finish(42);
    }
    if(child<0)finish(251);
    REC(exit_group, 800, SYS(wait4,child,&status,0,0,0,0)==child);
    REC(exit_group, 801, status);
    child=SYS(clone,SIGCHLD,0,0,0,0,0);
    if(child==0){SYS(exit,19,0,0,0,0,0);finish(252);}
    if(child<0)finish(253);
    REC(exit, 800, SYS(wait4,child,&status,0,0,0,0)==child);
    REC(exit, 801, status);
}

static void d13_owned_lock_peer(void) {
    long fd=SYS(openat,AT_FDCWD,"fixture",O_RDWR,0,0,0);
    if(fd<0)finish(154);
    struct flock own={.l_type=F_WRLCK,.l_whence=0,.l_start=4,.l_len=d13_negative?2:3};
    if(SYS(fcntl,fd,F_SETLK,&own,0,0,0))finish(155);
    long parent=SYS(getpid,0,0,0,0,0,0);
    long c=SYS(clone,SIGCHLD,0,0,0,0,0);
    if(c==0){
        struct flock q={.l_type=F_WRLCK,.l_whence=0,.l_start=4,.l_len=1};
    REC(fcntl, 800, SYS(fcntl,fd,F_GETLK,&q,0,0,0));
    REC(fcntl, 801, q.l_type==F_WRLCK && q.l_pid==parent && q.l_start==4 && q.l_len==3);
        q.l_type=F_WRLCK;q.l_whence=0;q.l_start=12;q.l_len=2;
    REC(fcntl, 802, SYS(fcntl,fd,F_SETLK,&q,0,0,0));
        /* A second independent owner checks the child actually holds it. */
        long cc=SYS(clone,SIGCHLD,0,0,0,0,0);
        if(cc==0){
            long owner=SYS(getppid,0,0,0,0,0,0);
            struct flock block={.l_type=F_WRLCK,.l_whence=0,.l_start=12,.l_len=1};
    REC(fcntl, 803, SYS(fcntl,fd,F_GETLK,&block,0,0,0));
    REC(fcntl, 804, block.l_type==F_WRLCK && block.l_pid==owner && block.l_start==12 && block.l_len==2);
            finish(18);
        }
        int st=-1;if(cc<1 || SYS(wait4,cc,&st,0,0,0,0)!=cc || st!=(18<<8))finish(156);
        finish(19);
    }
    int code=-1;
    if(c<1 || SYS(wait4,c,&code,0,0,0,0)!=c || code!=(19<<8))finish(157);
    own.l_type=F_UNLCK;
    if(SYS(fcntl,fd,F_SETLK,&own,0,0,0))finish(158);
    c=SYS(clone,SIGCHLD,0,0,0,0,0);
    if(c==0){
        struct flock q={.l_type=F_WRLCK,.l_whence=0,.l_start=4,.l_len=3};
    REC(fcntl, 805, SYS(fcntl,fd,F_GETLK,&q,0,0,0));
    REC(fcntl, 806, q.l_type);
        finish(20);
    }
    if(c<1 || SYS(wait4,c,&code,0,0,0,0)!=c || code!=(20<<8))finish(159);
    close_fd(fd);
}

static void d13_wait_epoll(void) {
    int ep=(int)open_epoll(); struct epoll_event event={0};
    clear_mask();install_b3_action(SIGUSR1,(uintptr_t)d13_saw_signal,SA_SIGINFO,0);
    install_b3_action(SIGUSR2,(uintptr_t)d13_saw_signal,SA_SIGINFO,0);
    d13_armed(ep);
    REC(epoll_pwait, 800, SYS(epoll_pwait,ep,&event,1,-1,0,8));
    REC(epoll_pwait, 801, d13_sigseen);
    REC(epoll_pwait, 802, d13_sigcount);
    close_fd(ep);
}

static void d13_wait_suspend(void) {
    clear_mask();install_b3_action(SIGUSR1,(uintptr_t)d13_saw_signal,SA_SIGINFO,0);
    install_b3_action(SIGUSR2,(uintptr_t)d13_saw_signal,SA_SIGINFO,0);
    uint64_t suspended=0, blocked=(UINT64_C(1)<<(SIGUSR1-1))|(UINT64_C(1)<<(SIGUSR2-1));
    if(SYS(rt_sigprocmask,0,&blocked,0,8,0,0)) finish(147);
    d13_armed(-1);
    REC(rt_sigsuspend, 800, SYS(rt_sigsuspend,&suspended,8,0,0,0,0));
    REC(rt_sigsuspend, 801, d13_sigseen);
    REC(rt_sigsuspend, 802, d13_sigcount);
    uint64_t after=0;
    REC(rt_sigsuspend, 803, SYS(rt_sigprocmask,0,0,&after,8,0,0));
    REC(rt_sigsuspend, 804, (after&blocked)==blocked);
}

static void d13_plain_path_and_pipe(void) {
    long dir=SYS(mkdirat,AT_FDCWD,"d13-mode-zero",0700,0,0,0);
    if(dir)finish(148);
    dir=SYS(openat,AT_FDCWD,"d13-mode-zero",O_RDONLY|O_DIRECTORY,0,0,0);
    if(dir<0)finish(149);
    long fd=SYS(openat,dir,"owned",O_CREAT|O_EXCL|O_RDWR,0600,0,0);
    if(fd<0)finish(150);
    close_fd(fd);if(SYS(fchmod,dir,0,0,0,0,0))finish(151);
    struct stat s={0};
    REC(newfstatat, 800, SYS(newfstatat,dir,"owned",&s,0,0,0));
    REC(openat, 800, SYS(openat,dir,"owned",O_RDONLY,0,0,0));
    if(SYS(fchmod,dir,0700,0,0,0,0))finish(152);
    close_fd(dir);open_pipe();
    long was=SYS(fcntl,pipefds[1],F_GETFL,0,0,0,0);
    REC(fcntl, 800, SYS(fcntl,pipefds[1],F_SETFL,was|O_DIRECT,0,0,0));
    REC(fcntl, 801, !!(SYS(fcntl,pipefds[1],F_GETFL,0,0,0,0)&O_DIRECT));
    if(SYS(write,pipefds[1],"ABC",3,0,0,0)!=3 ||
       SYS(write,pipefds[1],d13_negative?"QY":"XY",2,0,0,0)!=2)finish(153);
    char c=0;
    REC(fcntl, 802, SYS(read,pipefds[0],&c,1,0,0,0));
    REC(fcntl, 803, c);
    REC(fcntl, 804, SYS(read,pipefds[0],&c,1,0,0,0));
    REC(fcntl, 805, c);
    close_fd(pipefds[0]);close_fd(pipefds[1]);
    fd=open_file();unsigned long page=b4_pagesize();
    long p=SYS(mmap,0,page,5,MAP_PRIVATE,fd,0);
    REC(mmap, 800, p>=0);
    if(p<0)finish(154);
    REC(mmap, 801, little_value((const unsigned char *)p,3));
    if(SYS(munmap,p,page,0,0,0,0))finish(155);
    close_fd(fd);
    struct futex_waitv waiter={0};_Alignas(4) uint32_t word=3;
    waiter.uaddr=(uint64_t)(uintptr_t)&word;waiter.val=2;waiter.flags=2;
    struct __kernel_timespec abs={0,0};
    if(SYS(clock_gettime,1,&abs,0,0,0,0))finish(156);
    abs.tv_sec+=5;
    REC(futex_waitv, 800, SYS(futex_waitv,&waiter,1,0,&abs,1,0));
}

static void d13_owned_tls(void) {
    static _Alignas(16) unsigned char child_stack[32768];
    static _Alignas(16) unsigned char tls[64]={73};
    tls[0]=d13_negative?74:73;int code=0;
    void *top=child_stack+sizeof(child_stack);
    long child=d13_clone_tls(SIGCHLD|CLONE_SETTLS,top,tls);
    if(child<1 || SYS(wait4,child,&code,0,0,0,0)!=child)finish(157);
    REC(clone, 800, code);
    REC(clone, 801, code);
    child=d13_clone_tls(SIGCHLD|CLONE_VM|CLONE_VFORK|CLONE_SETTLS,top,tls);
    if(child<1 || SYS(wait4,child,&code,0,0,0,0)!=child)finish(158);
    REC(clone, 802, code);
}

static void d13_child_signal(void) {
    uint64_t bit=UINT64_C(1)<<(SIGUSR1-1), prev=0;
    if(SYS(rt_sigprocmask,0,&bit,&prev,8,0,0))finish(159);
    long parent=SYS(getpid,0,0,0,0,0,0),child=SYS(clone,SIGCHLD,0,0,0,0,0);
    if(child==0){
        siginfo_t info={0};
        struct __kernel_timespec timer={30,0};
    REC(kill, 800, SYS(rt_sigtimedwait,&bit,&info,&timer,8,0,0));
    REC(kill, 801, info.si_code);
    REC(kill, 802, info.si_pid==parent);
        finish(43);
    }
    if(child<=0)finish(160);
    siginfo_t queued={0};queued.si_signo=SIGUSR1;queued.si_code=-1;
    queued.si_pid=(int)parent;queued.si_uid=(unsigned)SYS(getuid,0,0,0,0,0,0);
    REC(kill, 803, d13_negative?SYS(rt_sigqueueinfo,child,SIGUSR1,&queued,0,0,0):SYS(kill,child,SIGUSR1,0,0,0,0));
    int status=0;
    if(SYS(wait4,child,&status,0,0,0,0)!=child || status!=(43<<8))finish(161);
    if(SYS(rt_sigprocmask,2,&prev,0,8,0,0))finish(162);
}
