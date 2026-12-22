# DetSim 文件系统模拟的 POSIX 符合性审阅

范围：`src/subsys/fs/fsstate.cpp`、`fd_manager.cpp`、`src/subsys/io.cpp`、
`src/core/syscall/handlers.cpp`、`src/core/syscall/dispatcher.cpp` 中注册为
EMULATED 的文件系统/描述符类系统调用。参考语义为 Linux x86-64（模拟 uname
报告的 6.8 内核）与 POSIX.1-2017；两者不同的地方单独注明。行为判断用宿主机
6.8 内核的小型探针逐项验证。

## 结论摘要

整体模型对 dqlite/SQLite 一类负载所需的路径解析、`openat`、读写、`pread`/
`pwrite`、`lseek`、`stat`/`statx`、`getdents64`、符号链接、权限位和快照恢复
是自洽的。本轮找到并修复了 7 处明确的偏差；其余未覆盖或有意简化的行为在
“已知简化与未支持”一节列出，不再把会崩溃 tracer 的路径留作隐含行为。

### 已修复

| # | 位置 | 修复前 | 修复后 / 依据 |
| --- | --- | --- | --- |
| 1 | `FileSystemState::do_lseek` | 对 pipe/socket 的 fd 先查 `open_files`，返回 `EBADF`；eventfd/epoll 同样 `EBADF` | POSIX：不可寻址对象返回 `ESPIPE`（pipe/FIFO/socket）。Linux 的 eventfd/epoll 使用 `noop_llseek`，返回 `0`，现按对象类型分别返回 `ESPIPE` / `0` |
| 2 | `FileSystemState::do_access` | 所有非目录文件的 `W_OK` 一律 `EACCES`（注释称“只读虚拟存储”），但 `open(O_WRONLY)`/`write` 实际可写 | 去掉该特判，按 `S_IWUSR` 等 owner 权限位判断；guest 创建的 0600 文件 `access(W_OK)` 现在返回 0 |
| 3 | `FileSystemState::resolve_path_checked` + `do_access` | 搜索权限要求目录的 0111 三个位全为 1（0750 的目录也失败），且失败时抛 `runtime_error` 让 tracer 报错退出 | 单一固定身份按 owner 执行位 `S_IXUSR` 判断；无权限是正常的 `-EACCES` 返回值 |
| 4 | `FileSystemState::do_unlinkat` / `leaf_unlink_flags` | `unlinkat(..., AT_REMOVEDIR)` 直接抛 “Directory removal is unsupported” | `AT_REMOVEDIR` 复用 `do_rmdir` 语义：目录被删除、文件返回 `ENOTDIR`、非空目录 `ENOTEMPTY`，与 POSIX `unlinkat` 一致 |
| 5 | `FileSystemState::do_rmdir` | `rmdir("/")` 返回 `EINVAL`；`rmdir(".")`/`rmdir("..")` 都返回 `EINVAL` | 对齐 Linux：`/` 为 `EBUSY`，`.` 为 `EINVAL`，`..` 为 `ENOTEMPTY` |
| 6 | `FileSystemState::do_ftruncate` | 对以 `O_RDONLY` 打开的普通文件返回 `EINVAL` | 普通文件只读时返回 `EBADF`；非普通文件（目录等）仍为 `EINVAL`（Linux 探针一致） |
| 7 | `FileSystemState::do_access` 的 `AT_EMPTY_PATH` | fd 指向 socket/pipe/eventfd/epoll 时抛 “not modeled” | 这些描述符在虚拟 profile 中按 0600 建模：`F_OK`/`R_OK`/`W_OK` 成功，`X_OK` 返回 `EACCES`。另外 `emu_vfs_statat` 的 `AT_EMPTY_PATH` 已能对 `AT_FDCWD` 取 cwd（与当前 Ubuntu 6.8 内核一致） |

附带改进：最小元数据模式下 `struct stat` 不再把 `st_nlink`/`st_blksize`/
`st_blocks` 全留 0，改为目录 `nlink=2`、普通文件/符号链接 `nlink=1`、
`blksize=4096`、`blocks=ceil(size/512)`；`statx` 直接复用该结果。

### 核对为符合 POSIX 的行为（抽查）

* 路径解析逐组件处理 `.`/`..` 和符号链接（`..` 先跟随链接目标再回退），
  链接展开超过 40 层返回 `ELOOP`；`NAME_MAX=255`，超长返回 `ENAMETOOLONG`；
  `open(O_CREAT)` 对尾随 `/` 返回 `EISDIR`（Linux 实测），`open` 普通文件加
  `/` 返回 `ENOTDIR`。
* `open/openat`：非法的 `O_ACCMODE==3`、`O_CREAT|O_DIRECTORY` 返回 `EINVAL`；
  `O_EXCL` 只与 `O_CREAT` 组合生效，对已存在对象（含悬空符号链接）返回
  `EEXIST`；`O_NOFOLLOW` 打开符号链接返回 `ELOOP`；目录只允许只读打开；
  `O_CREAT` 的新文件 mode 会与进程 umask 相与；`O_CLOEXEC` 记录在描述符表中。
* `read`/`write`：读只写 fd 为 `EBADF`，读目录为 `EISDIR`；写只读 fd 为
  `EBADF`；`O_APPEND` 写到末尾并更新偏移；`count==0` 不触碰数据；文件读在
  写回 guest 失败时回滚偏移；pipe 的 `PIPE_BUF=4096` 原子性、读写端错误、
  EOF、`O_NONBLOCK` 返回 `EAGAIN` 并通过 pending I/O 唤醒。
* `pread64`/`pwrite64`/`pwritev`：负偏移 `EINVAL`，不改变文件偏移，非文件描述符
  返回 `ESPIPE`；`O_APPEND` 下 `pwrite` 仍追加（Linux 行为，POSIX 文字未定义）。
* `ftruncate`：负长度先于 fd 检查返回 `EINVAL`；只读普通文件 `EBADF`；文件
  截断/扩展保持 `st_size` 和 mtime 同步。
* `stat`/`fstat`/`lstat`/`newfstatat`/`statx`：跟随/不跟随符号链接、
  `AT_EMPTY_PATH`、非法 flags 返回 `EINVAL`、输出指针非法 `EFAULT`（不修改
  文件系统状态）。
* `chdir`/`getcwd`：非目录返回 `ENOTDIR`，大小不足 `ERANGE`，`size==0`
  `EINVAL`，写入失败 `EFAULT`。
* `readlink`/`readlinkat`：不跟随末尾链接，非链接 `EINVAL`，`bufsiz<=0`
  `EINVAL`，按 bufsiz 截断且不写 NUL。
* `getdents64`：返回 `.`/`..`，`d_off` 是下一项的位置，缓冲不足返回 `EINVAL`，
  部分写出后返回已写字节数。
* `unlink`/`unlinkat`/`rename*`/`mkdir*`/`rmdir` 的基本错误码（`ENOENT`、
  `EEXIST`、`ENOTDIR`、`EISDIR`、`ENOTEMPTY`、`EINVAL` 非法 flags、
  `RENAME_NOREPLACE` 冲突返回 `EEXIST`）与 Linux 一致；`rename` 替换目标
  文件并保留源 inode 身份。
* `pipe/pipe2`：`O_CLOEXEC`/`O_NONBLOCK`、容量 65536、读端关闭后写返回
  `EPIPE`、关闭两端回收 pipe；分配失败回滚。
* `memfd_create`/`eventfd`/`eventfd2` 的 flags 校验、`eventfd` 的 8 字节读写
  与溢出 `EAGAIN`、`ftruncate` 后 `fstat` 大小等与 Linux 模型一致。
* `umask` 保存每进程创建掩码并用于后续 `open(O_CREAT)`/`mkdir`。

## 已知简化与未支持的 POSIX 行为

这些是模型边界（大多以 `runtime_error` 明确拒绝或按固定的单进程 profile
简化），不是本轮改动的回归：

1. **命名空间对象生命周期**：VFS 以路径为 key，打开的描述符直接引用路径。
   因而删除/重命名/截断一个仍被打开或被文件映射的对象会显式拒绝
   （`require_namespace_mutable`/`require_unmapped_file`）；而 POSIX 要求
   `unlink` 已打开文件成功、已打开文件在关闭前仍可访问。目录重命名同样未实现，
   `rename` 目录会抛错；粘滞位目录的修改未实现；`link`/`linkat`/`symlink`/
   `symlinkat`/`mknod` 未实现（读取 host 映射的符号链接可以）。
2. **描述符语义**：`dup`/`dup2`/`dup3`、`fchdir` 被拒绝；`open` 的每个 fd 各自
   持有偏移而非共享 open file description（没有 fork/exec，所以影响有限）。
   `fcntl` 仅支持 `F_GETFL`/`F_GETFD`/`F_SETFD`/`F_SETFL`，`F_SETLK`/`F_GETLK`
   等记录锁未实现；`flock` 因每个 tracee 独立 VFS、无其他进程共享 inode，
   只需接受/释放就可满足 dqlite，未建真实等待队列。
3. **权限与身份**：固定单身份，`access*` 只按 owner 权限位判断，且
   `AT_EACCESS` 与 `AT_SYMLINK_NOFOLLOW` 在结果上视为同一套权限；
   `open`/`stat`/`chdir`/`mkdir`/`unlink` 等路径调用本身不做权限检查（只由
   `access*` 报告），`st_uid/st_gid` 在最小元数据模式下为 0。这是为了保持
   状态与宿主 uid 无关的有意简化。
4. **stat 元数据**：最小模式不记录 atime/ctime、`st_dev`/`st_rdev`、
   `st_uid/st_gid`（均为 0）；目录 `nlink` 固定 2 不随子目录变化；`statx`
   忽略请求 mask 返回完整基本字段（`stx_mask` 标明）。`statx` 对
   `AT_FDCWD + AT_EMPTY_PATH` 返回 `ENOENT`（vanilla 6.8 行为，Ubuntu 6.8
   已支持取 cwd）。
5. **管道/stdio**：pipe 写端对端关闭不投递 `SIGPIPE`（只返回 `EPIPE`）；需要
   部分进度的阻塞写直接拒绝；容量与原子写阈值固定。stdin/stdout/stderr
   建模为不可 seek 的捕获流，stdout/stderr 追加写且 `fstat` 大小固定为 0。
6. **稀疏/大文件**：`ftruncate`/`fallocate` 单次密集增长超过 64 MiB 会抛错，
   而不是允许任意稀疏文件；不支持 `fallocate` 的 `PUNCH_HOLE`/`COLLAPSE`/
   `ZERO_RANGE` 等扩展模式（返回 `EOPNOTSUPP`/拒绝）。
7. **不支持的 open flags / syscall**：`O_PATH`、`O_TMPFILE`、`O_DIRECT`、
   `O_ASYNC`、`O_NOATIME` 会抛错；`creat`、`truncate`、`chmod*`、`chown*`、
   `utime*`、`xattr*`、`mount*`、`execve*`、`sync*`、`readahead`、
   `io_uring*` 等被 dispatcher 标记为 UNSUPPORTED 直接拒绝；
   `sendfile`/`splice`/`copy_file_range` 也未实现。`getdents`（旧 ABI）拒绝，
   只有 `getdents64`。
8. **目录游标**：`getdents64` 的 cookie 是重建后的条目序号，目录在两次调用间
   被修改时不保证 POSIX 的“不重复、不遗漏”快照语义；`lseek` 对目录
   `SEEK_END` 返回 `EINVAL`（Linux 实现细节不同，POSIX 未规定）。
9. **Linux 与 POSIX 文字差异**：`open(O_RDONLY|O_TRUNC)` 当前不截断
   （POSIX 称 unspecified，Linux 会截断）；带 `O_APPEND` 的 `pwrite` 追加写
   （Linux 行为）。如需完全跟 Linux ABI 需要另行决定。
10. **mmap**：文件映射通过匿名 VMA + 来源记录模拟，只支持可读的私有映射，
    写时不会回写文件；`MAP_SHARED` 被拒绝。

## 新增的 choose 支持（文件系统及其它模拟调用）

实现上把“询问 choose 插件”抽成 `emu_choose_result(pid, info)`（`src/subsys/
net/emu.cpp`）；`emu_syscall_choice_supported()` 增加了文件系统/描述符类调用，
`emu_syscall_uses_generic_choice()` 由它派生（除 `gettimeofday` 与 `recvfrom`
外所有支持的选择点都要求导出 `choose_<syscall>`）。`emu_process_syscall()`
在分派前统一调用该 helper，各文件系统/网络 handler 也在默认模型之前调用：
插件返回 `nullptr` 时走原模型；返回 `choose_out` 时用 `out->rval` 作为返回值
并跳过默认 handler，`out->len[i]` 非零时把 `out->args[i]` 的 `len[i]` 字节
写到第 i 个系统调用参数的 guest 地址（`emu_apply_choose_out`，原有 ABI）。
`gettimeofday` 保留自己的时间步进路径，`recvfrom` 保留自动候选枚举。

新增可选为 `ChoosePoint` 的文件系统/描述符调用：

`read`, `write`, `writev`, `pread64`, `pwrite64`, `pwritev`, `open`, `openat`,
`close`, `lseek`, `stat`, `fstat`, `lstat`, `newfstatat`, `statx`, `chdir`,
`getcwd`, `readlink`, `readlinkat`, `getdents64`, `access`, `faccessat`,
`faccessat2`, `unlink`, `unlinkat`, `rename`, `renameat`, `renameat2`, `mkdir`,
`mkdirat`, `rmdir`, `ftruncate`, `fallocate`, `fadvise64`, `fsync`, `fdatasync`,
`fcntl`, `ioctl`, `flock`, `memfd_create`, `pipe`, `pipe2`, `eventfd`,
`eventfd2`。

随后把同一套机制推广到其余可安全物化结果的模拟调用：

* 时间/系统信息/进程状态：`time`, `uname`, `rt_sigaction`, `setitimer`,
  `getitimer`, `umask`, `getrlimit`, `prlimit64`, `prctl`。这些调用统一在
  `emu_process_syscall()` 入口被选择点拦截（`uname` 在 `handle_uname`）；
  输出缓冲区位置：`time`/`uname`→`args[0]`，`getrlimit`/`getitimer`→
  `args[1]`，`setitimer`/`rt_sigaction` 旧值→`args[2]`，`prlimit64`→`args[3]`。
* 套接字：`sendto`, `socket`, `connect`, `bind`, `listen`, `accept`, `accept4`,
  `setsockopt`, `getsockopt`, `getsockname`, `getpeername`。`sendto`/
  `connect`/`bind`/`listen`/`setsockopt` 用于注入 errno 或短写；`getsockopt`/
  `getsockname`/`getpeername` 可用 `args[3]`/`args[4]` 或 `args[1]`/`args[2]`
  合成输出；`accept`/`accept4` 与 `read`/`write` 一样进入 `finish_io_call`，
  返回 `-EAGAIN` 会挂起等待重试。`socket`/`accept`/`accept4` 会创建描述符，
  与 `open`/`pipe` 一样，非空分支只能用于失败注入，成功路径返回 `nullptr`。
* `poll`, `epoll_*`, `futex`, `nanosleep`, `clock_nanosleep`, `pselect6`,
  线程生命周期调用、`mmap`/`munmap`/`madvise` 以及所有 REJECT 调用仍不是
  选择点。

语义要点：

* 失败分支完全跳过默认模型：例如 `choose_write` 返回 `-ENOSPC` 时文件内容、
  大小和偏移不变；`choose_read` 返回 `-EIO` 时偏移不变；`choose_openat`
  返回 `-EACCES` 时不分配描述符。
* 输出缓冲区的参数下标按真实 ABI：`read`/`pread64`→`args[1]`；
  `stat`/`fstat`/`lstat`→`args[1]`；`newfstatat`→`args[2]`；`statx`→
  `args[4]`；`getcwd`→`args[0]`；`readlink`→`args[1]`；`readlinkat`→
  `args[2]`；`getdents64`→`args[1]`。缓冲区由 `malloc`/`new` 分配，由
  `choose_out` 析构函数释放。
* `read`/`write` 的已物化分支仍进入 `finish_io_call`：在阻塞描述符上返回
  `-EAGAIN` 会像默认模型一样挂起为 pending I/O（重试后执行默认模型，这是与
  既有 `choose_read` 一致的边界）。
* `open`/`openat`/`pipe`/`pipe2`/`eventfd`/`eventfd2`/`memfd_create` 的默认
  模型负责维护描述符表，因此非空分支只应用于注入失败（`rval=-errno`），
  成功路径返回 `nullptr`。`mmap`/`munmap`/`madvise` 及未注册为 EMULATED 的
  调用仍不是选择点。
* 文档同步修正：`skills/choose-synthesis.md` 里 `getrandom` 示例的缓冲区
  下标 `args[1]` 是错的（第 1 个参数是长度），已改为 `args[0]`，并补充了
  文件系统选择点的模式说明。

回归测试：

* `tests/fs_choice/`：新 fixture（tracee、`choose.cpp`、`check.sh`），逐一验证
  `write`/`read`/`lseek`/`fstat`/`newfstatat`/`access`/`close`/`unlink`/
  `unlinkat` 的默认分支与 choice 1 分支（含合成的 `struct stat` 写回、
  `AT_REMOVEDIR`、失败不推进偏移等），已加入 `tests/run_all.sh` 的
  dedicated suites。
* `tests/sys_choice/`：系统信息与套接字选择点 fixture，验证 `uname` 合成
  utsname、`prlimit64` 合成 rlimit、`time` 返回值+输出、`umask` 返回值、
  `socket` 注入 `EMFILE`、`connect` 注入 `ENETUNREACH` 的默认/分支行为，同样
  加入 dedicated suites。
* `tests/fs_ext/fs_ext.c` 增加 POSIX 边界回归：`lseek(pipe)` → `ESPIPE`、
  `ftruncate(O_RDONLY)` → `EBADF`、`rmdir("/")` → `EBUSY`；fixture 仍打印
  `FSEXT_OK`。
* 原有 `bugs/redisraft-commit-bound/lab/detsim_read_eio/run.sh` 仍通过。
* Agent 侧 `tests/test_choose.py` / `tests/test_tools.py` 增加矩阵分类、注册和
  无 handler 警告的断言；全部 324 个 unittest 通过。

## 兼容性复核（已有 examples 与 dqlite）

在最终代码上重新构建了 NP=1/2/3/5 tracer，并对已有示例与 dqlite 做了回归：

* **examples**：每个配置以多节点 `sw N` + `si` 批处理跑若干步，退出码 0 且无
  `DetSim state/execution error` / `requires a ChooseFunc` / `not supported`
  诊断：
  `examples/raft/raft.json`、`examples/raft/raft_check.json`、
  `examples/redisraft/raft.json`、`examples/redisraft/raft_check.json`、
  `examples/rococo/rococo.json`（带 FSMap）、
  `examples/opencbdc-tx/opencbdc-2pc-fast.json`（NP=5）、
  `examples/bakery/bakery.json`（NP=1）。
  这些示例使用的是修改前编译好的 `plugins/choose.so`（只导出
  `choose_gettimeofday`），能直接加载说明 `choose_in`/`choose_out` 的布局与
  ABI 未变——本次在 `emu.h` 只追加了 `emu_choose_result` 声明和标准头文件，
  结构体字段零改动。
* **dqlite 单客户端 mock**：`sut/dqlite/test/detsim/run.sh` 输出
  `DQLITE_DETSIM_OK`，通过。
* **dqlite 四组适配用例**：`sut/dqlite/test/detsim/run_cases.sh` 用 NP=2/NP=3
  tracer 全部通过：`PASS prepared`、`PASS stream (batches=3 rows=300)`、
  `PASS multi (A and B each see count=6 sum=21)`、
  `PASS snapshot (restore + insert/read: SNAP_PHASE2_OK)`。
  dqlite 的 `build-detsim` 可执行文件未重新编译（仍是原 tracee 二进制），
  仅替换 tracer 即通过，说明修改对已有 dqlite 环境向后兼容。
* **默认行为**：新增的 choose 支持是 opt-in 的——只有配置了对应
  `ChoosePoint` 且插件导出了 `choose_<syscall>` 才会被调用；未配置的示例/
  dqlite 走与原先相同的默认模型（`gettimeofday` 与 `recvfrom` 路径保持
  原实现）。POSIX 修复只影响此前的错误边界（`access(W_OK)`、pipe
  `lseek`、`ftruncate(O_RDONLY)`、`AT_REMOVEDIR`、`rmdir("/")`、stat 最小
  字段等），不会改变已有示例的主流程；上述回归已验证。
* Agent 侧 `CHOICE_SYSCALLS` 与 DetSim 的 `emu_syscall_choice_supported()`
  逐项核对一致（71 项），`tests/run_all.sh` 的 DEDICATED 增加
  `fs_choice`/`sys_choice`；`tests/.gitignore` 忽略新 fixture 的构建产物。
