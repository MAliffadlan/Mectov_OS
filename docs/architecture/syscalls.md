# System Call Subsystem Architecture

Mectov OS implements a modular System Call interface via software interrupt `int 0x80` (DPL=3 gate), allowing Ring 3 user applications to securely invoke kernel services.

---

## 🛰️ Modular Dispatch Architecture (`src/sys/syscall.c`)

Syscall handling is refactored into domain-specific sub-handlers to keep the kernel monolithic architecture structured and maintainable:

```
+--------------------------------------------------------------------+
|                         int 0x80 (isr128)                          |
+--------------------------------------------------------------------+
|                      syscall_handler(registers_t*)                 |
+--------------------------------------------------------------------+
         |                 |                 |                 |
  +--------------+  +--------------+  +--------------+  +--------------+
  | syscall_gui  |  | syscall_vfs  |  | syscall_proc |  | syscall_net  |
  +--------------+  +--------------+  +--------------+  +--------------+
```

---

## 📋 Syscall Register ABI

* **Syscall Number**: Passed in `EAX`.
* **Arguments**: Passed in `EBX`, `ECX`, `EDX`, `ESI`, `EDI`.
* **Return Value**: Returned in `EAX`.

---

## 🗂️ System Call Table

The authoritative numbering is `src/include/syscall.h`, and the table below is
generated from it by `scripts/gen_syscall_doc.py`. Do not edit the block by
hand: `scripts/syscall_doc_test.py` (wired into `make check` and CI) fails when
the committed table and the header disagree, so a syscall added without
re-running the generator is a red gate rather than a stale document.

<!-- BEGIN GENERATED: syscall table (scripts/gen_syscall_doc.py) -->

132 syscalls, generated from `src/include/syscall.h`.
The **Implementation** column is derived from the `case SYS_*:` sites in
`src/sys/syscall*.c`; an empty cell means the handler lives in a file this
script could not attribute.

| ID | Syscall | Implementation | Arguments -> return |
|---|---|---|---|
| 1 | `SYS_PRINT` | `syscall.c` | Print string. EBX=str_ptr, ECX=color |
| 2 | `SYS_OPEN` | `syscall_vfs.c` | Open VFS file. EBX=filename_ptr → return fd |
| 3 | `SYS_READ` | `syscall_vfs.c` | Read file. EBX=fd, ECX=buf_ptr, EDX=size → return bytes_read |
| 4 | `SYS_WRITE` | `syscall_vfs.c` | Write file. EBX=fd, ECX=buf_ptr, EDX=size → return bytes_written |
| 5 | `SYS_CLOSE` | `syscall_vfs.c` | Close file. EBX=fd |
| 6 | `SYS_MALLOC` | `syscall.c` | Allocate memory. EBX=size → return pointer |
| 7 | `SYS_FREE` | `syscall.c` | Free memory. EBX=pointer |
| 8 | `SYS_GET_TICKS` | `syscall.c` | Get timer ticks → return ticks |
| 9 | `SYS_YIELD` | `syscall.c` | Yield CPU to scheduler |
| 10 | `SYS_EXIT` | `syscall.c` | Exit current task |
| 11 | `SYS_DRAW_RECT` | `syscall_gui.c` | Draw rect. EBX=win_id, ECX=x, EDX=y, ESI=(w<<16)\|h, EDI=color |
| 12 | `SYS_DRAW_TEXT` | `syscall_gui.c` | Draw text. EBX=win_id, ECX=x, EDX=y, ESI=str_ptr, EDI=color |
| 13 | `SYS_GET_KEY` | `syscall_gui.c` | Get keyboard char (non-blocking) → return char or 0 |
| 14 | `SYS_GET_MOUSE` | `syscall_gui.c` | Get mouse state → EAX=x, EBX=y, ECX=buttons |
| 15 | `SYS_CREATE_WINDOW` | `syscall_gui.c` | EBX=x, ECX=y, EDX=w, ESI=h, EDI=title_ptr -> win_id |
| 16 | `SYS_GET_EVENT` | `syscall_gui.c` | EBX=win_id, ECX=event_ptr |
| 17 | `SYS_UPDATE_WINDOW` | `syscall_gui.c` | EBX=win_id |
| 18 | `SYS_THREAD_CREATE` | `syscall_proc.c` | EBX=entry, ECX=priority, EDX=page_dir → return TID |
| 19 | `SYS_SLEEP` | `syscall_proc.c` | EBX=ticks |
| 20 | `SYS_GET_PID` | `syscall_proc.c` | → return current TID |
| 21 | `SYS_SET_PRIORITY` | `syscall_proc.c` | EBX=tid, ECX=priority |
| 22 | `SYS_GET_PRIORITY` | `syscall_proc.c` | EBX=tid → return priority |
| 23 | `SYS_IPC_CREATE` | `syscall_ipc.c` | EBX=key → return qid |
| 24 | `SYS_IPC_SEND` | `syscall_ipc.c` | EBX=qid, ECX=type, EDX=data_ptr, ESI=len → return 0/-1 |
| 25 | `SYS_IPC_RECV` | `syscall_ipc.c` | EBX=qid, ECX=type_out, EDX=data_out, ESI=len_out → return 0/-1 |
| 26 | `SYS_IPC_DESTROY` | `syscall_ipc.c` | EBX=qid |
| 27 | `SYS_IPC_TRY_SEND` | `syscall_ipc.c` | EBX=qid, ECX=type, EDX=data_ptr, ESI=len → return 0/-1 |
| 28 | `SYS_IPC_TRY_RECV` | `syscall_ipc.c` | EBX=qid, ECX=type_out, EDX=data_out, ESI=len_out → return 0/-1 |
| 29 | `SYS_VMM_MAP` | `syscall.c` | EBX=vaddr, ECX=paddr, EDX=flags → return 0/-1 |
| 30 | `SYS_VMM_ALLOC` | `syscall.c` | EBX=vaddr, ECX=flags → return vaddr or 0 |
| 31 | `SYS_VMM_FREE` | `syscall.c` | EBX=vaddr → return 0/-1 |
| 32 | `SYS_PIPE` | `syscall_vfs.c` | EBX=pipefd_ptr[2] → return 0/-1 |
| 33 | `SYS_GET_TIME` | `syscall.c` | EBX=rtc_time_t* ptr |
| 34 | `SYS_PLAY_SOUND` | `syscall.c` | EBX=freq Hz (20..20000), ECX=duration_ms (0..5000) -> 0 ok / -1 rejected |
| 35 | `SYS_GET_SYSINFO` | `syscall.c` | EBX=sysinfo_t* ptr |
| 36 | `SYS_GET_PCI_INFO` | `syscall.c` | EBX=pci_device_t* ptr, ECX=max_count -> returns count |
| 37 | `SYS_LIST_DIR` | `syscall_vfs.c` | EBX=dir_entry_t* array, ECX=max_count, EDX=parent_node -> returns count |
| 38 | `SYS_STAT_FILE` | `syscall_vfs.c` | EBX=path_ptr -> returns node_idx or -1 |
| 39 | `SYS_DNS_RESOLVE` | `syscall_net.c` | EBX=domain_ptr -> returns 0 (async) |
| 40 | `SYS_TCP_CONNECT` | `syscall_net.c` | EBX=ip_ptr(4 bytes), ECX=port -> returns 0 |
| 41 | `SYS_TCP_SEND` | `syscall_net.c` | EBX=data_ptr, ECX=len -> returns 0/-1 |
| 42 | `SYS_TCP_RECV` | `syscall_net.c` | EBX=buf_ptr, ECX=max_len -> returns bytes_read or state (<0) |
| 43 | `SYS_NET_STATUS` | `syscall_net.c` | -> returns packed status: dns_resolved\|tcp_state\|dns_ip |
| 44 | `SYS_SET_STDOUT_IPC` | `syscall_ipc.c` | EBX=ipc_qid (0 to disable) |
| 45 | `SYS_EXEC_CMD` | `syscall_proc.c` | EBX=cmd_string_ptr -> returns 0 |
| 46 | `SYS_GET_TASKS` | `syscall_proc.c` | EBX=sys_task_info_t* array, ECX=max_count -> returns count |
| 47 | `SYS_GET_WINDOWS` | `syscall.c` | EBX=sys_win_info_t* array, ECX=max_count -> returns count |
| 48 | `SYS_KILL_TASK` | `syscall_proc.c` | EBX=tid -> returns 0/-1 |
| 49 | `SYS_GET_LAUNCH_ARG` | `syscall_proc.c` | EBX=buf_ptr, ECX=max_len -> returns length |
| 50 | `SYS_CREATE_FILE` | `syscall_vfs.c` | EBX=path_ptr -> returns 0/-1 |
| 51 | `SYS_LOAD_LIBRARY` | `syscall.c` | EBX=lib_name_ptr -> returns base_address of export table |
| 52 | `SYS_SET_VOLUME` | `syscall.c` | EBX=volume (0-100) |
| 53 | `SYS_GET_VOLUME` | `syscall.c` | -> returns volume (0-100) |
| 54 | `SYS_PLAY_WAV` | `syscall.c` | EBX=pcm_data_ptr, ECX=length, EDX=sample_rate -> returns 0 |
| 55 | `SYS_STOP_WAV` | `syscall.c` | -> returns 0 |
| 56 | `SYS_CLIPBOARD_COPY` | `syscall.c` | EBX=str_ptr, ECX=len -> returns len |
| 57 | `SYS_CLIPBOARD_PASTE` | `syscall.c` | EBX=buf_ptr, ECX=max_len -> returns len |
| 58 | `SYS_DELETE_FILE` | `syscall_vfs.c` | EBX=path_ptr -> returns 0/-1 |
| 59 | `SYS_MKDIR` | `syscall_vfs.c` | EBX=path_ptr -> returns 0/-1 |
| 60 | `SYS_RENAME_FILE` | `syscall_vfs.c` | EBX=old_path_ptr, ECX=new_path_ptr -> returns 0/-1 |
| 61 | `SYS_SEM_CREATE` | `syscall.c` | EBX=initial_count -> returns sem_id or -1 |
| 62 | `SYS_SEM_WAIT` | `syscall.c` | EBX=sem_id -> returns 0/-1 (blocks if count==0) |
| 63 | `SYS_SEM_POST` | `syscall.c` | EBX=sem_id -> returns 0/-1 |
| 64 | `SYS_SEM_DESTROY` | `syscall.c` | EBX=sem_id -> returns 0/-1 |
| 65 | `SYS_FUTEX_WAIT` | `syscall.c` | EBX=addr, ECX=expected -> 0 slept, -1 value changed |
| 66 | `SYS_FUTEX_WAKE` | `syscall.c` | EBX=addr, ECX=max_waiters -> returns woken count |
| 67 | `SYS_UDP_BIND` | `syscall_net.c` | EBX=port -> returns 0/-1 |
| 68 | `SYS_UDP_SEND` | `syscall_net.c` | EBX=ip_ptr, ECX=dst_port, EDX=data_ptr, ESI=len -> 0/-1 |
| 69 | `SYS_UDP_RECV` | `syscall_net.c` | EBX=buf_ptr, ECX=max_len -> bytes copied |
| 70 | `SYS_TCP_CLOSE` | `syscall_net.c` | EBX=conn_id -> returns 0/-1 |
| 71 | `SYS_FORK` | `syscall_proc.c` | -> child tid (parent) / 0 (child) / -1 |
| 72 | `SYS_WAITPID` | `syscall_proc.c` | EBX=pid, ECX=status_ptr, EDX=options -> child tid / 0 (WNOHANG) / -1 |
| 73 | `SYS_KILL` | `syscall_proc.c` | EBX=pid, ECX=sig -> 0/-1 |
| 74 | `SYS_SIGNAL` | `syscall_proc.c` | EBX=sig, ECX=handler(0=default,1=SIG_IGN,else fn) -> old handler |
| 75 | `SYS_SIGRETURN` | `syscall_proc.c` | restore the frame saved before a signal handler |
| 76 | `SYS_GETPPID` | `syscall_proc.c` | -> parent task id |
| 77 | `SYS_EXEC` | `syscall_proc.c` | EBX=path_ptr, ECX=arg_ptr(optional) -> never returns on success, -1 on failure |
| 78 | `SYS_SHMGET` | `syscall.c` | EBX=key, ECX=size -> shm id (1-based) or -1 |
| 79 | `SYS_SHMAT` | `syscall.c` | EBX=shmid -> base VA or 0 |
| 80 | `SYS_SHMDT` | `syscall.c` | EBX=addr -> 0/-1 |
| 81 | `SYS_SHMCTL` | `syscall.c` | EBX=shmid, ECX=cmd(0=IPC_RMID) -> 0/-1 |
| 82 | `SYS_MMAP` | `syscall.c` | EBX=size -> base VA (reserved, frames on fault) or 0 |
| 83 | `SYS_MUNMAP` | `syscall.c` | EBX=base VA (from mmap) -> 1 or 0 |
| 84 | `SYS_DUP2` | `syscall.c` | EBX=oldfd, ECX=newfd -> newfd or -1 |
| 85 | `SYS_TCP_LISTEN` | `syscall_net.c` | EBX=port -> conn_id or -1 |
| 86 | `SYS_SIGACTION` | `syscall_proc.c` | EBX=sig, ECX=&sigaction(in,opt), EDX=&sigaction(old,opt) -> 0/-1 |
| 87 | `SYS_SIGPROCMASK` | `syscall_proc.c` | EBX=how(0/1/2), ECX=&set(in,opt), EDX=&oldset(opt) -> 0/-1 |
| 88 | `SYS_SETPGID` | `syscall_proc.c` | EBX=pid(0=self), ECX=pgid(0=self) -> 0/-1 |
| 89 | `SYS_GETPGRP` | `syscall_proc.c` | -> pgrp of the calling task |
| 90 | `SYS_SETSID` | `syscall_proc.c` | -> new session id (task becomes group+session leader) |
| 91 | `SYS_TCSETPGRP` | `syscall_proc.c` | EBX=fd, ECX=pgrp -> 0/-1 (set foreground pgrp) |
| 92 | `SYS_TCGETPGRP` | `syscall_proc.c` | EBX=fd -> foreground pgrp |
| 93 | `SYS_MMAP_FILE` | `syscall.c` | EBX=fd, ECX=flags(MMAP_FILE_SHARED) -> base VA or 0 |
| 94 | `SYS_MSYNC` | `syscall.c` | EBX=base VA (from mmap_file) -> 1 written/0 failed |
| 95 | `SYS_LSEEK` | `syscall_vfs.c` | EBX=fd, ECX=offset, EDX=whence(SEEK_*) -> new offset or -1 |
| 96 | `SYS_FSTAT` | `syscall_vfs.c` | EBX=fd, ECX=stat_t* -> 0 or -1 |
| 97 | `SYS_POLL` | `syscall.c` | EBX=pollfd_t*, ECX=nfds, EDX=timeout_ms -> ready count / 0 / -1 |
| 98 | `SYS_SELECT` | `syscall.c` | EBX=nfds, ECX=readfds*, EDX=writefds*, ESI=exceptfds*, EDI=timeout_ms -> ready count / 0 / -1 |
| 99 | `SYS_GETCWD` | `syscall.c` | EBX=buf, ECX=size -> 0 or -1 |
| 100 | `SYS_CHDIR` | `syscall.c` | EBX=path -> 0 or -1 |
| 101 | `SYS_CLOCK_GETTIME` | `syscall.c` | EBX=clock_id, ECX=timespec_t* -> 0 or -1 |
| 102 | `SYS_CHMOD` | `syscall_vfs.c` | EBX=path_ptr, ECX=mode (9 bits) -> 0 or -1 |
| 103 | `SYS_CHOWN` | `syscall_vfs.c` | EBX=path_ptr, ECX=uid, EDX=gid -> 0 or -1 (root only) |
| 104 | `SYS_CLONE` | `syscall_proc.c` | EBX=entry, ECX=child_stack (0=default), EDX=tls_base (0=none) -> child: 0, parent: TID |
| 105 | `SYS_TLS_SET` | `syscall_proc.c` | EBX=tls_base (TCB VA, 0 = remove) -> 0 or -1. Sets CURRENT task's %gs |
| 106 | `SYS_GETRLIMIT` | `syscall_proc.c` | EBX=resource (RLIMIT_*), ECX=rlimit_t* {cur,max} -> 0 or -1 |
| 107 | `SYS_SETRLIMIT` | `syscall_proc.c` | EBX=resource, ECX=rlimit_t* {cur,max} -> 0 or -1 (POSIX privilege rules) |
| 108 | `SYS_SOCKET` | `syscall_net.c` | EBX=domain (AF_INET), ECX=type (SOCK_*) -> fd or -1 |
| 109 | `SYS_BIND` | `syscall_net.c` | EBX=fd, ECX=sockaddr_t* -> 0 or -1 |
| 110 | `SYS_LISTEN` | `syscall_net.c` | EBX=fd, ECX=backlog (ignored; slots are the backlog) -> 0 or -1 |
| 111 | `SYS_ACCEPT` | `syscall_net.c` | EBX=fd -> fd of one completed inbound connection or -1 |
| 112 | `SYS_CONNECT` | `syscall_net.c` | EBX=fd, ECX=sockaddr_t* -> 0 (handshake started) or -1 |
| 113 | `SYS_SENDTO` | `syscall_net.c` | EBX=fd, ECX=buf, EDX=len, ESI=sockaddr_t* (NULL for stream) -> sent or -1 |
| 114 | `SYS_RECVFROM` | `syscall_net.c` | EBX=fd, ECX=buf, EDX=max, ESI=src ip[4] (optional), EDI=src port* (optional) -> n/0/-1 |
| 115 | `SYS_MOUNT` | `syscall_vfs.c` | EBX=path (mount point), ECX="ext2"\|"fat32", EDX=ATA drive -> 0 or -1 (root only) |
| 116 | `SYS_UMOUNT` | `syscall_vfs.c` | EBX=path -> 0 or -1 (root only) |
| 117 | `SYS_GETRANDOM` | `syscall.c` | EBX=buf, ECX=buflen -> 0 or -1 |
| 118 | `SYS_FB_MAP` | `syscall.c` | EBX=fb_info_t* -> 0 or -1 |
| 119 | `SYS_FB_RELEASE` | `syscall.c` | (no args) -> 0 or -1; only the current owner |
| 120 | `SYS_FSYNC` | `syscall.c` | EBX=fd -> 0 ok / -1 error (flush dirty mmap pages of the file) |
| 121 | `SYS_SYNC` | `syscall.c` | (no args) -> 0 ok / -1 error (flush all dirty mmap pages) |
| 122 | `SYS_SYMLINK` | `syscall_vfs.c` | EBX=target_ptr, ECX=linkpath_ptr -> 0 / node / -1, -2 EEXIST |
| 123 | `SYS_READLINK` | `syscall_vfs.c` | EBX=path_ptr, ECX=buf, EDX=size -> byte count or -1 |
| 124 | `SYS_HARDLINK` | `syscall_vfs.c` | EBX=existing_ptr, ECX=newpath_ptr -> 0 / -1 / -2 EEXIST / -3 not-file / -4 empty |
| 125 | `SYS_STAT` | `syscall.c` | EBX=path_ptr, ECX=stat_k_t* -> 0 / -1 (follows final symlink) |
| 126 | `SYS_LSTAT` | `syscall_vfs.c` | EBX=path_ptr, ECX=stat_k_t* -> 0 / -1 (does NOT follow) |
| 127 | `SYS_FUTEX_WAIT_TIMEOUT` | `syscall.c` | EBX=addr, ECX=expected, EDX=timeout_ms -> 0 released (woken or swept), -1 changed, -2 bad ptr |
| 128 | `SYS_NICE` | `syscall.c` | EBX=tid, ECX=nice -> 0 / -1 EINVAL / -2 EPERM / -3 ESRCH |
| 129 | `SYS_GETNICE` | `syscall.c` | EBX=tid -> nice value (-20..19) or -3 ESRCH |
| 130 | `SYS_FUTEX_REQUEUE` | `syscall.c` | EBX=addr, ECX=expected, EDX=mutex_addr, ESI=max_wake -> n handled / -1 changed / -2 bad |
| 131 | `SYS_PTY_ALLOC` | `syscall.c` | (no args) -> master local fd or -1 |
| 132 | `SYS_PTY_OPEN` | `syscall.c` | EBX=master_fd -> slave local fd or -1 |

<!-- END GENERATED -->

---

## 🗺️ File-Backed mmap (`SYS_MMAP_FILE` 93 / `SYS_MSYNC` 94)

`SYS_MMAP_FILE` maps an open VFS `FILE` fd into the task's mmap window
(`0x40000000..0x80000000`), completing the Unix memory model: a file lives in
memory and its pages are demand-paged *from the disk*.

- **Lazy fault-in**: no bytes are read at mmap time. Each page faults in on
  first access; the `#PF` handler reads that page's sectors straight off the
  ATA disk via `vfs_read_file_offset()` — an *unlocked* offset-aware reader
  that takes only `ata_lock` (innermost). A user fault can fire while the
  same CPU holds `vfs_lock` (e.g. `SYS_READ` copying into an mmap'd buffer),
  so the fault path must never take `vfs_lock` itself.
- **Dirty tracking**: pages fault in read-only; the first write faults again
  (RO→RW upgrade), marks the page dirty in a per-region kmalloc'd bitmap, and
  remaps it writable. The bitmap is per-task: fork() deep-copies it, since
  file-backed pages carry `PAGE_SHARED` and stay shared (never COW'd).
- **Write-back**: `SYS_MSYNC` and `SYS_MUNMAP` flush dirty pages back to the
  file with a whole-file read-modify-write (files ≤ disk size). The file's
  CURRENT size is the write-back bound: bytes written past EOF are dropped
  (POSIX — a MAP_SHARED mapping never grows a file; growth comes from
  write()/ftruncate), and a concurrent writer is never clobbered. The mapping
  records the VFS node itself, so closing the fd after mmap is legal.
- **Fork**: file-backed PTEs are `PAGE_SHARED` so `vmm_clone_address_space`
  leaves them shared between parent and child (true MAP_SHARED semantics);
  exec/exit discard mappings without writeback (POSIX-style).
- Demo: `run /apps/mmapfiledemo.mct` (see `apps/mmapfiledemo.c`).

---

## 📍 POSIX File Positioning & Metadata (`SYS_LSEEK` 95 / `SYS_FSTAT` 96)

Completes the file I/O model next to file-backed mmap: descriptors now track a
read/write **offset**, reads honor it, writes can **append**, and apps can
query metadata without re-resolving a path.

- **Offset-aware reads**: `SYS_READ` no longer starts from byte 0 every time.
  The fd layer reads at the descriptor's current offset via
  `vfs_read_file_offset()` (the unlocked offset reader built for mmap faults
  — takes only `ata_lock`, safe under `fd_lock`) and advances the offset by
  the bytes read, POSIX-style. `FS_FILE` nodes get full offset semantics;
  dev/proc nodes keep the legacy whole-read path.
- **`SYS_LSEEK`**: `SEEK_SET`/`SEEK_CUR`/`SEEK_END` reposition the
  descriptor offset and return the new value. Negative results and non-file
  descriptors (pipes) return -1; seeking a pipe is rejected.
- **`O_APPEND`**: `SYS_OPEN`'s third argument (mode) is now stored on the
  descriptor. Writes on an `O_APPEND` fd always land at the end of the file
  regardless of the current offset — matching POSIX.
- **`SYS_FSTAT`**: fills a `stat_t {size, type, node_idx, parent,
  data_sector, name}` from the fd's VFS node — no path resolution needed, no
  race on rename. `type` mirrors `fs_type_t` (0=file, 1=dir, 2=dev).
- Writes remain whole-file read-modify-write (files ≤ 4 KB), with the
  descriptor offset / O_APPEND selecting the splice point.
- Demo: `run /apps/lseekfiledemo.mct` (see `apps/lseekfiledemo.c`).

---

## 🔌 POSIX Socket API (`SYS_SOCKET` 108 … `SYS_RECVFROM` 114, v38.43)

An fd-integrated socket layer: `socket()` and `accept()` return ordinary
file descriptors, so `read`/`write`/`close`/`poll`/`select` are
socket-aware and apps can treat a socket like any other fd.

- **`SYS_SOCKET` (domain, type)**: allocates an `FD_TYPE_SOCKET`
  descriptor (`SOCK_STREAM`/`SOCK_DGRAM` stored in the flags field). The
  TCP conn id is attached later by `listen`/`connect` (`sock_conn` = -1
  until then).
- **`SYS_BIND` (fd, sockaddr_t {family, port, ip})**: records the local
  port on the descriptor (the TCP stack assigns ephemeral ports itself for
  clients); a DGRAM bind also arms the stack's single global UDP binding.
- **`SYS_LISTEN` (fd, backlog)**: `net_tcp_listen(port)`. Backlog is the
  free-slot count: a LISTEN slot **never mutates into a connection** — each
  inbound SYN spawns a fresh child slot that completes the handshake on its
  own (`listen_parent` links it to the listener).
- **`SYS_ACCEPT` (fd)**: non-blocking — returns an fd for one ESTABLISHED
  child (marked `accepted`, one call per child) or -1. Poll the listener
  for POLLIN (an accept-able child exists).
- **`SYS_CONNECT` (fd, sockaddr_t*)**: returns once the SYN is out; poll
  the fd for POLLOUT (= ESTABLISHED).
- **`SYS_SENDTO`/`SYS_RECVFROM`**: with an address → UDP datagram
  (`recvfrom` fills the last peer's ip/port via `net_udp_peer`); without →
  stream send/recv on the attached conn.
- Poll readiness: listener → POLLIN when accept would return; stream →
  POLLOUT when established, POLLIN when `rx_len > 0` or EOF, POLLHUP when
  closed/reset.
- Demo: `run /apps/tcpserver.mct` — client phase (connect to a host echo
  server at 10.0.2.2:9999) then server phase (listen :8080, accept the
  host's hostfwd connection, PING→PONG). CI: `scripts/socktest.py`.

---

## 🗻 Runtime Mount Table (`SYS_MOUNT` 115 / `SYS_UMOUNT` 116, v38.42)

A mount point is an empty VFS directory node retyped to the backend's
`FS_*_DIR` — the existing type-based dispatch then routes read/write/
create/delete to the real filesystem — and `src/sys/vfs_mount.c` records
which drive + root key backs it so umount can undo the mapping.

- Boot mounts (`/ext2` drive 1, `/fat32` drive 3) are the table's first
  entries, registered from both `vfs_init` paths (fresh + loaded disk).
- **`SYS_MOUNT` (path, "ext2"|"fat32", drive)** — root only: creates the
  mount point when missing (must be an empty dir when present), runs
  `ext2_init`/`fat32_init` for the drive, populates the subtree from the
  real disk, registers the mount. Shell: `mount /mnt fat32 3`.
- **`SYS_UMOUNT` (path)** — root only: drops the subtree (data on disk is
  untouched), restores a plain `FS_DIR`, persists the node table. Shell:
  `umount /mnt`; `mount` with no args lists active mounts over serial.
- Limitation (until the backends grow per-volume state): ext2.c/fat32.c
  keep one global superblock each. Since v38.78 the VFS layer calls
  `mount_select_for_node()` before every backend op, which retargets the
  backend at the node's own volume (re-init only on drive mismatch, atomic
  under vfs_lock) — same-kind volumes coexist correctly for all
  syscall-atomic use. `df` pins the boot drives for stable rows.
- CI: `scripts/mount_test.py` — umount → refuse-non-mount → remount →
  fat32demo passes on the remounted filesystem.

---

## ⚡ FPU/SSE Context Switching (v38.41)

Every `task_t` carries a 16-byte-aligned 512-byte `fxsave` image
(`src/sys/fpu.c`); `schedule()` swaps it eagerly (fxsave out / fxrstor in)
with IF=0 under `task_lock`, so any number of FPU users — DOOM's x87
(kernel-mode, inside the shell task) and Ring 3 float/SSE code — can be
preempted against each other safely.

- Per-CPU bring-up (`fpu_init_cpu`) in `kernel_main` + every AP's
  `ap_main`: CR0 EM=0/MP=1/TS=0, CR4 OSFXSR|OSXMMEXCPT, CPUID-checked with
  a no-op fallback; builds the canonical `fninit` clean-state template.
- Task lifecycle: creation seeds the clean template, `fork()` inherits the
  parent's live state (flushed first — POSIX), `exec()` resets to clean.
- Exceptions: #NM is a logged safety net (the eager scheme never sets TS);
  #XM from Ring 3 delivers `SIGFPE` (default action terminates, 128+8).
- Demo: `run /apps/fputest.mct` — two forked processes accumulating in the
  live x87 register stack AND an SSE register across preemptions and
  across fork; both must stay exact. CI: `scripts/fputest.py`.
