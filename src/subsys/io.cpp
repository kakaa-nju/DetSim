#include "io.h"
#include <cstring>
#include <cerrno>
#include "pending_io.h"
#include "guest.h"
#include "monitor.h"
#include "utils.h"
#include "fs/fsstate.h"
#include "net/sockstate.h"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <stdexcept>
#include <sys/ioctl.h>
#include <climits>

namespace {
FdManager& descriptors() {
  auto manager=ptmc_state.fd_managers[ptmc_state.cursor];
  if (!manager) throw std::runtime_error("Virtual descriptor manager missing");
  return *manager;
}
FileSystemState& files() {return ptmc_state.fs_states[ptmc_state.cursor];}
SockState& network() {return ptmc_state.sock_states[ptmc_state.cursor];}
void require_file(int fd) {
  if (!files().open_files.contains(fd))
    throw std::runtime_error("Descriptor registry has no corresponding file payload");
}
bool iovec_range_ok(uintptr_t address,size_t length) {
  if (address>uintptr_t(INTPTR_MAX) || length>uintptr_t(INTPTR_MAX)-address) return false;
  // L4/L5/LAM limits are not captured. Admit only the common low domain,
  // excluding its final guard page, even for a zero-length payload base.
  constexpr uintptr_t low_user_limit=(uintptr_t(1)<<47)-4096;
  if (address>=low_user_limit || length>low_user_limit-address)
    throw std::runtime_error("Unsupported iovec high user address range");
  return true;
}

long import_guest_iovecs(pid_t pid, const iovec* guest, size_t raw_count,
                         std::vector<iovec>& entries, size_t& total,
                         const char* op_name) {
  const uint32_t count = static_cast<uint32_t>(raw_count);
  if (count > 1024) return -EINVAL;
  const auto metadata = reinterpret_cast<uintptr_t>(guest);
  // The kernel preflights the complete metadata span before importing item 0.
  // A zero count must not inspect the metadata pointer at all.
  if (count && !iovec_range_ok(metadata, count * sizeof(iovec))) return -EFAULT;
  entries.resize(count);
  // Linux imports all metadata before checking any payload address. Within
  // each item it reads len then base before rejecting a negative length,
  // without consulting the next item after that rejection.
  for (size_t i = 0; i < count; ++i) {
    const auto item = metadata + i * sizeof(iovec);
    if (!guest_read_exact(pid, reinterpret_cast<const void*>(item + offsetof(iovec, iov_len)),
                          &entries[i].iov_len, sizeof(entries[i].iov_len))) return -EFAULT;
    if (!guest_read_exact(pid, reinterpret_cast<const void*>(item + offsetof(iovec, iov_base)),
                          &entries[i].iov_base, sizeof(entries[i].iov_base))) return -EFAULT;
    if (entries[i].iov_len > size_t(SSIZE_MAX)) return -EINVAL;
  }
  constexpr size_t max_rw_count = 0x7ffff000;
  // Single-iov import_ubuf clips before access_ok; multi-iov import validates
  // every raw payload range before clipping. Both follow metadata validation.
  if (count == 1) entries[0].iov_len = std::min(entries[0].iov_len, max_rw_count);
  for (const auto& entry : entries)
    if (!iovec_range_ok(reinterpret_cast<uintptr_t>(entry.iov_base), entry.iov_len)) return -EFAULT;
  total = 0;
  for (auto& entry : entries) {
    entry.iov_len = std::min(entry.iov_len, max_rw_count - total);
    total += entry.iov_len;
  }
  if (total > 64 * 1024 * 1024)
    throw std::runtime_error(std::string(op_name) + " staging exceeds 64MiB model limit");
  return 0;
}

bool scatter_to_guest(pid_t pid, const std::vector<iovec>& entries,
                      const char* data, size_t len) {
  size_t copied = 0;
  for (const auto& entry : entries) {
    if (copied >= len) break;
    if (!entry.iov_len) continue;
    const size_t chunk = std::min(entry.iov_len, len - copied);
    if (!guest_write_exact(pid, entry.iov_base, data + copied, chunk))
      return false;
    copied += chunk;
  }
  return true;
}
}

long emu_read(int fd, void* destination, size_t count) {
  auto& manager=descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  switch (manager.get_fd_type(fd)) {
    case FdType::SOCKET: {
      const auto* socket=network().get_socket(fd);
      if (!socket) throw std::runtime_error("Socket descriptor has no payload");
      return socket->type==SOCK_DGRAM
                 ? network().do_recvfrom(fd,destination,count,0,nullptr,nullptr)
                 : network().do_recv(fd,destination,count,0);
    }
    case FdType::PIPE: return files().do_pipe_read(fd,destination,count);
    case FdType::EVENTFD: {
      if (count < 8) return -EINVAL;
      uint64_t value = 0;
      const ssize_t result = files().do_eventfd_read(fd, &value);
      if (result != 8) return result;
      if (!guest_write_exact(ptmc_state.pids[ptmc_state.cursor], destination,
                             &value, sizeof(value)))
        return -EFAULT;
      return 8;
    }
    case FdType::EPOLL: return -EINVAL;
    case FdType::FILE:
    case FdType::STDIO: {
      require_file(fd);
      auto& description=files().open_files.at(fd);
      const auto& node=files().filesystem.at(description.path);
      const auto offset=description.offset;
      if (offset<0) throw std::runtime_error("Negative virtual file offset");
      const size_t available =
          (S_ISCHR(node.metadata.st_mode) && description.path == std::string("\0urandom", 8))
              ? std::min<size_t>(count, 256 * 1024)
              : (size_t(offset) >= node.content.size() ? 0 : node.content.size() - size_t(offset));
      std::vector<char> buffer(std::min(count,available));
      const auto result=files().do_read(fd,buffer.data(),buffer.size());
      if (result>0 && !guest_write_exact(ptmc_state.pids[ptmc_state.cursor],destination,buffer.data(),size_t(result))) {
        description.offset=offset;
        return -EFAULT;
      }
      return result;
    }
    default: throw std::runtime_error("Unsupported virtual descriptor kind");
  }
}

long emu_write(int fd, const void* source, size_t count) {
  auto& manager=descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  switch (manager.get_fd_type(fd)) {
    case FdType::SOCKET: {
      const auto* socket=network().get_socket(fd);
      if (!socket) throw std::runtime_error("Socket descriptor has no payload");
      return socket->type==SOCK_DGRAM
                 ? network().do_sendto(fd,source,count,0,nullptr,0)
                 : network().do_send(fd,source,count,0);
    }
    case FdType::PIPE: return files().do_pipe_write(fd,source,count);
    case FdType::EVENTFD: {
      if (count != 8) return -EINVAL;
      uint64_t value = 0;
      if (!guest_read_exact(ptmc_state.pids[ptmc_state.cursor], source,
                            &value, sizeof(value)))
        return -EFAULT;
      return files().do_eventfd_write(fd, value);
    }
    case FdType::EPOLL: return -EINVAL;
    case FdType::FILE:
    case FdType::STDIO: {
      require_file(fd);
      if ((manager.get_status_flags(fd)&O_ACCMODE)==O_RDONLY) return -EBADF;
      if (count) files().require_unmapped_file(files().open_files.at(fd).path);
      std::vector<char> buffer(count);
      if (!guest_read_exact(ptmc_state.pids[ptmc_state.cursor],source,buffer.data(),count)) return -EFAULT;
      return files().do_write(fd,buffer.data(),count);
    }
    default: throw std::runtime_error("Unsupported virtual descriptor kind");
  }
}

long emu_pread64(int fd, void* destination, size_t count, int64_t offset) {
  auto& manager=descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  if (manager.get_fd_type(fd)!=FdType::FILE) return -ESPIPE;
  if (offset<0) return -EINVAL;
  if (!count) return files().do_pread(fd,nullptr,0,offset);
  constexpr size_t max_rw_count=0x7ffff000;
  count=std::min(count,max_rw_count);
  if (count>64*1024*1024)
    throw std::runtime_error("pread staging exceeds 64MiB model limit");
  std::vector<char> buffer(count);
  const long result=files().do_pread(fd,buffer.data(),count,offset);
  if (result>0 && !guest_write_exact(ptmc_state.pids[ptmc_state.cursor],destination,
                                     buffer.data(),size_t(result)))
    return -EFAULT;
  return result;
}

long emu_pwrite64(int fd, const void* source, size_t count, int64_t offset) {
  auto& manager=descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  if (manager.get_fd_type(fd)!=FdType::FILE) return -ESPIPE;
  if (offset<0) return -EINVAL;
  constexpr size_t max_rw_count=0x7ffff000;
  count=std::min(count,max_rw_count);
  if (!count) return files().do_pwrite(fd,nullptr,0,offset);
  if (count>64*1024*1024)
    throw std::runtime_error("pwrite staging exceeds 64MiB model limit");
  std::vector<char> buffer(count);
  if (!guest_read_exact(ptmc_state.pids[ptmc_state.cursor],source, buffer.data(), count))
    return -EFAULT;
  return files().do_pwrite(fd,buffer.data(),count,offset);
}

long emu_readv(int fd, const iovec* guest, size_t raw_count) {
  auto& manager = descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  const auto type = manager.get_fd_type(fd);
  if (type == FdType::EPOLL) return -EINVAL;
  if ((type == FdType::FILE || type == FdType::STDIO || type == FdType::PIPE) &&
      (manager.get_status_flags(fd) & O_ACCMODE) == O_WRONLY) return -EBADF;

  const pid_t pid = ptmc_state.pids[ptmc_state.cursor];
  std::vector<iovec> entries;
  size_t total = 0;
  const long import_err = import_guest_iovecs(pid, guest, raw_count, entries, total, "readv");
  if (import_err) return import_err;

  switch (type) {
    case FdType::SOCKET: {
      const auto* socket = network().get_socket(fd);
      if (!socket) throw std::runtime_error("Socket descriptor has no payload");
      std::string out;
      if (socket->type == SOCK_STREAM) {
        const ssize_t res = network().peek_tcp_bytes(fd, total, out);
        if (res <= 0) return res;
        if (!scatter_to_guest(pid, entries, out.data(), size_t(res))) return -EFAULT;
        network().consume_tcp_bytes(fd, size_t(res));
        return res;
      }
      const ssize_t res = network().peek_udp_bytes(fd, total, out);
      if (res < 0) return res;
      if (socket->shut_rd) return 0;
      if (res > 0 && !scatter_to_guest(pid, entries, out.data(), size_t(res))) return -EFAULT;
      network().consume_udp_front(fd);
      return res;
    }
    case FdType::PIPE: {
      auto& fs = files();
      auto it = fs.pipe_fds_.find(fd);
      if (it == fs.pipe_fds_.end() || it->second < 0) return -EBADF;
      auto pipe_it = fs.pipes_.find(it->second);
      if (pipe_it == fs.pipes_.end()) return -EBADF;
      auto& pipe = pipe_it->second;
      if (total == 0) return 0;
      if (pipe.buffer.empty()) return pipe.write_closed ? 0 : -EAGAIN;
      const size_t to_read = std::min(total, pipe.buffer.size());
      std::vector<char> out(pipe.buffer.begin(), pipe.buffer.begin() + to_read);
      if (!scatter_to_guest(pid, entries, out.data(), to_read)) return -EFAULT;
      pipe.buffer.erase(pipe.buffer.begin(), pipe.buffer.begin() + to_read);
      return static_cast<long>(to_read);
    }
    case FdType::EVENTFD: {
      if (total < 8) return -EINVAL;
      const auto* event = files().get_eventfd(fd);
      if (!event) throw std::runtime_error("Eventfd descriptor has no counter payload");
      if (event->counter == 0) return -EAGAIN;
      uint64_t value = event->semaphore ? 1 : event->counter;
      if (!scatter_to_guest(pid, entries, reinterpret_cast<const char*>(&value), sizeof(value)))
        return -EFAULT;
      uint64_t committed = 0;
      return files().do_eventfd_read(fd, &committed);
    }
    case FdType::FILE:
    case FdType::STDIO: {
      require_file(fd);
      auto& description = files().open_files.at(fd);
      const auto& node = files().filesystem.at(description.path);
      if (S_ISDIR(node.metadata.st_mode)) return -EISDIR;
      if (total == 0) return 0;
      const auto offset = description.offset;
      if (offset < 0) throw std::runtime_error("Negative virtual file offset");
      const size_t available = size_t(offset) >= node.content.size()
                                   ? 0 : node.content.size() - size_t(offset);
      const size_t to_read = std::min(total, available);
      if (to_read == 0) return 0;
      if (!scatter_to_guest(pid, entries, node.content.data() + offset, to_read))
        return -EFAULT;
      description.offset = offset + static_cast<off_t>(to_read);
      return static_cast<long>(to_read);
    }
    default:
      throw std::runtime_error("Unsupported virtual descriptor kind");
  }
}

long emu_writev(int fd, const iovec* guest, size_t raw_count) {
  auto& manager=descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  const auto type=manager.get_fd_type(fd);
  if (type==FdType::EPOLL) return -EINVAL;
  if (type==FdType::EVENTFD) return -EINVAL;
  if (type==FdType::FILE || type==FdType::STDIO) require_file(fd);
  // Accepted sockets have their own access contract, rather than file flags.
  if ((type==FdType::FILE || type==FdType::STDIO || type==FdType::PIPE) &&
      (manager.get_status_flags(fd)&O_ACCMODE)==O_RDONLY) return -EBADF;

  const pid_t pid=ptmc_state.pids[ptmc_state.cursor];
  std::vector<iovec> entries;
  size_t total=0;
  const long import_err=import_guest_iovecs(pid,guest,raw_count,entries,total,"writev");
  if (import_err) return import_err;
  if (type==FdType::SOCKET) {
    const auto* socket=network().get_socket(fd);
    if (!socket) throw std::runtime_error("Socket descriptor has no payload");
    if (socket->domain!=AF_INET || socket->type!=SOCK_STREAM || !socket->connected)
      throw std::runtime_error("Unsupported writev socket; requires connected modeled TCP");
    if (socket->shut_wr) return -EPIPE;
  } else if (type==FdType::FILE || type==FdType::STDIO) {
    if (total) files().require_unmapped_file(files().open_files.at(fd).path);
  } else {
    throw std::runtime_error("Unsupported writev descriptor kind");
  }

  // Host-only staging may fail, but no file offset, timestamp or queue changes
  // until every effective byte is available. Linux's partial-fault effects are
  // deliberately unsupported, rather than manufactured EFAULT/partial writes.
  std::string payload(total,'\0');
  size_t offset=0;
  for (const auto& entry:entries) {
    if (entry.iov_len && !guest_read_exact(pid,entry.iov_base,payload.data()+offset,entry.iov_len))
      throw std::runtime_error("Unsupported writev payload fault before resource commit");
    offset+=entry.iov_len;
  }
  if (type==FdType::SOCKET) {
    // The existing TCP model has an unbounded queue: commit one entire chunk.
    // A zero-byte route probe publishes no EOF marker or empty chunk.
    const long result=network().do_send_buffer(fd,payload);
    if (result<0) throw std::runtime_error("Unsupported writev non-routable TCP endpoint");
    return result;
  }
  return files().do_write(fd,payload.data(),payload.size());
}

long emu_pwritev(int fd, const iovec* guest, size_t raw_count, int64_t offset) {
  auto& manager=descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  if (manager.get_fd_type(fd)!=FdType::FILE) return -ESPIPE;
  if (offset<0) return -EINVAL;
  const pid_t pid=ptmc_state.pids[ptmc_state.cursor];
  std::vector<iovec> entries;
  size_t total=0;
  const long import_err=import_guest_iovecs(pid,guest,raw_count,entries,total,"pwritev");
  if (import_err) return import_err;
  if (total) files().require_unmapped_file(files().open_files.at(fd).path);
  std::string payload(total,'\0');
  size_t copied=0;
  for (const auto& entry:entries) {
    if (entry.iov_len && !guest_read_exact(pid,entry.iov_base,payload.data()+copied,entry.iov_len))
      return -EFAULT;
    copied+=entry.iov_len;
  }
  return files().do_pwrite(fd,payload.data(),payload.size(),offset);
}

long emu_close(int fd) {
  require_no_pending_fd(ptmc_state.cursor, fd);
  auto& manager=descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  int result;
  switch (manager.get_fd_type(fd)) {
    case FdType::SOCKET: result=network().do_close(fd);break;
    case FdType::PIPE: result=files().do_pipe_close(fd);break;
    case FdType::EVENTFD: result=files().do_eventfd_close(fd);break;
    case FdType::EPOLL: result=network().do_epoll_close(fd);break;
    case FdType::FILE:
    case FdType::STDIO: require_file(fd);result=files().do_close(fd);break;
    default: throw std::runtime_error("Unsupported virtual descriptor kind");
  }
  if (!result) network().forget_fd(fd);
  return result;
}

long emu_fstat(int fd, struct stat* destination) {
  auto& manager=descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  struct stat value{};
  switch (manager.get_fd_type(fd)) {
    case FdType::FILE:
    case FdType::STDIO: {
      require_file(fd);
      const int result=files().do_fstat(fd,&value);
      if (result) return result;
      if (manager.get_fd_type(fd)==FdType::STDIO) value.st_size=0;
      break;
    }
    case FdType::SOCKET: value.st_mode=S_IFSOCK|0600;break;
    case FdType::PIPE: value.st_mode=S_IFIFO|0600;break;
    case FdType::EVENTFD: value.st_mode=S_IFREG|0600;break;
    case FdType::EPOLL: value.st_mode=0600;break;
    default: throw std::runtime_error("Unsupported virtual descriptor kind");
  }
  return guest_write_exact(ptmc_state.pids[ptmc_state.cursor],destination,&value,sizeof(value))?0:-EFAULT;
}
int emu_fcntl(int fd,int command,long argument) {
  if (command == F_SETFL) require_no_pending_fd(ptmc_state.cursor, fd);
  return descriptors().do_fcntl(fd,command,static_cast<int>(argument));
}
int emu_ftruncate(int fd, int64_t length) {
  if (length < 0) return -EINVAL;
  auto& manager=descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  if (manager.get_fd_type(fd)!=FdType::FILE) return -EINVAL;
  require_file(fd);
  return files().do_ftruncate(fd,length);
}

int emu_fallocate(int fd, int mode, int64_t offset, int64_t length) {
  auto& manager=descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  if (manager.get_fd_type(fd)!=FdType::FILE) return -ENODEV;
  require_file(fd);
  return files().do_fallocate(fd,mode,offset,length);
}

long emu_fadvise64(int fd, int64_t offset, int64_t length, int advice) {
  auto& manager=descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  if (manager.get_fd_type(fd)!=FdType::FILE) return -ESPIPE;
  if (offset < 0 || (length < 0 && length != -1)) return -EINVAL;
  if (advice < POSIX_FADV_NORMAL || advice > POSIX_FADV_NOREUSE) return -EINVAL;
  // Advising the kernel about caching has no semantic effect on the virtual
  // filesystem and deliberately does not alter its content or access time.
  return 0;
}
int emu_fsync(int fd) {
  auto& manager=descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  if (manager.get_fd_type(fd)!=FdType::FILE) return -EINVAL;
  require_file(fd);
  return files().do_fsync(fd);
}
int emu_fdatasync(int fd) {return emu_fsync(fd);}
int emu_ioctl(int fd, unsigned long request, void* argument) {
  request=static_cast<uint32_t>(request);
  auto& manager=descriptors();
  if (!manager.is_allocated(fd)) return -EBADF;
  if (request==FIOCLEX || request==FIONCLEX)
    return manager.do_fcntl(fd,F_SETFD,request==FIOCLEX?FD_CLOEXEC:0);
  // The profile's standard streams are captured non-terminal streams.
  if (request==TCGETS || request==TIOCGWINSZ) return -ENOTTY;
  if (request==FIONBIO) {
    require_no_pending_fd(ptmc_state.cursor, fd);
    int enabled;
    if (!guest_read_exact(ptmc_state.pids[ptmc_state.cursor],argument,&enabled,sizeof(enabled))) return -EFAULT;
    int flags=manager.get_status_flags(fd);
    return manager.do_fcntl(fd,F_SETFL,enabled?flags|O_NONBLOCK:flags&~O_NONBLOCK);
  }
  if (request==FIONREAD) {
    size_t bytes=0;
    switch (manager.get_fd_type(fd)) {
      case FdType::PIPE: {
        const auto& fs=files(); const int id=fs.pipe_fds_.at(fd);
        bytes=fs.pipes_.at(id>0?id:-id).buffer.size();break;
      }
      case FdType::SOCKET: {
        const auto* socket=network().get_socket(fd);
        if (!socket) throw std::runtime_error("Socket descriptor has no payload");
        if (socket->listening) return -EINVAL;
        if (socket->type==SOCK_DGRAM) {
          const auto it=network().udp_recv_buffers().find(fd);
          if (it!=network().udp_recv_buffers().end() && !it->second.empty()) bytes=it->second.front().content.size();
        } else {
          const auto it=network().tcp_connections().find(fd);
          if (it!=network().tcp_connections().end())
            for (const auto& message:it->second.recv_buffer) bytes+=message.size();
        }
        break;
      }
      case FdType::FILE: {
        require_file(fd);const auto& description=files().open_files.at(fd);
        const auto size=files().filesystem.at(description.path).content.size();
        bytes=size_t(description.offset)>=size?0:size-size_t(description.offset);break;
      }
      case FdType::STDIO: return -ENOTTY;
      default: throw std::runtime_error("Unsupported virtual ioctl descriptor kind");
    }
    const int value=static_cast<int>(std::min(bytes,size_t(INT_MAX)));
    return guest_write_exact(ptmc_state.pids[ptmc_state.cursor],argument,&value,sizeof(value))?0:-EFAULT;
  }
  throw std::runtime_error("Unsupported virtual ioctl request");
}

namespace {
/* One guest fd_set is FD_SETSIZE bits packed into longs. Linux only touches the
 * bytes covering nfds, not the whole set: bytes above the requested descriptor
 * range must survive a timeout/readiness update unchanged. */
constexpr int select_set_bytes = int(sizeof(uint64_t) * (FD_SETSIZE / 64));

int select_bytes(int nfds) {
  if (nfds <= 0) return 0;
  return (std::min(nfds, FD_SETSIZE) + 7) / 8;
}

bool set_bit(unsigned char* set, int fd) {
  return (set[fd / 8] >> (fd % 8)) & 1;
}
void put_bit(unsigned char* set, int fd) {
  set[fd / 8] = static_cast<unsigned char>(set[fd / 8] | (1u << (fd % 8)));
}
void clear_set(unsigned char* set) { std::memset(set, 0, select_set_bytes); }

uint32_t descriptor_readiness(int fd) {
  auto& manager = descriptors();
  const auto type = manager.get_fd_type(fd);
  if (type == FdType::FILE || type == FdType::STDIO) {
    require_file(fd);
    return POLLIN | POLLOUT;
  }
  if (type == FdType::EPOLL) {
    return network().epoll_ready(fd, ptmc_state.cursor) ? POLLIN : 0;
  }
  if (type == FdType::EVENTFD) {
    const auto* event = files().get_eventfd(fd);
    if (!event) throw std::runtime_error("Eventfd descriptor has no counter payload");
    uint32_t ready = 0;
    if (event->counter != 0) ready |= POLLIN;
    if (event->counter != UINT64_MAX) ready |= POLLOUT;
    return ready;
  }
  if (type != FdType::SOCKET && type != FdType::PIPE)
    throw std::runtime_error("Unsupported select descriptor kind");
  uint32_t ready = network().ready_events(fd, ptmc_state.cursor);
  if (type == FdType::SOCKET) {
    const auto* socket = network().get_socket(fd);
    if (!socket) throw std::runtime_error("Socket descriptor has no payload");
    if (socket->type == SOCK_STREAM && !socket->connected && !socket->listening)
      ready |= POLLOUT | POLLHUP;
  } else {
    const int key = files().pipe_fds_.at(fd);
    const auto& pipe = files().pipes_.at(std::abs(key));
    if (key > 0 && pipe.buffer.empty()) ready &= ~POLLIN;
    if (key < 0 && pipe.buffer.size() < FileSystemState::pipe_capacity) ready |= POLLOUT;
  }
  return ready;
}

long stage_guest_set(uintptr_t pointer, unsigned char* set, int bytes, bool& present) {
  present = pointer != 0 && bytes > 0;
  clear_set(set);
  if (!present) return 0;
  const pid_t pid = ptmc_state.pids[ptmc_state.cursor];
  if (!guest_read_exact(pid, reinterpret_cast<void*>(pointer), set, bytes))
    return -EFAULT;
  return 0;
}
} // namespace

static long select_scan_impl(int nfds, uintptr_t readfds, uintptr_t writefds,
                             uintptr_t exceptfds, bool materialize) {
  if (nfds < 0) return -EINVAL;
  const int limit = std::min(nfds, FD_SETSIZE);
  const int bytes = select_bytes(nfds);
  unsigned char read_in[select_set_bytes], write_in[select_set_bytes];
  unsigned char except_in[select_set_bytes];
  unsigned char read_out[select_set_bytes], write_out[select_set_bytes];
  unsigned char except_out[select_set_bytes];
  bool has_read = false, has_write = false, has_except = false;
  long error = stage_guest_set(readfds, read_in, bytes, has_read);
  if (error) return error;
  error = stage_guest_set(writefds, write_in, bytes, has_write);
  if (error) return error;
  error = stage_guest_set(exceptfds, except_in, bytes, has_except);
  if (error) return error;
  clear_set(read_out);
  clear_set(write_out);
  clear_set(except_out);

  auto& manager = descriptors();
  int ready_count = 0;
  for (int fd = 0; fd < limit; ++fd) {
    const bool want_read = has_read && set_bit(read_in, fd);
    const bool want_write = has_write && set_bit(write_in, fd);
    const bool want_except = has_except && set_bit(except_in, fd);
    if (!want_read && !want_write && !want_except) continue;
    if (!manager.is_allocated(fd)) return -EBADF;
    const uint32_t ready = descriptor_readiness(fd);
    bool fd_ready = false;
    if (want_read && (ready & (POLLIN | POLLHUP | POLLERR))) {
      put_bit(read_out, fd);
      fd_ready = true;
    }
    if (want_write && (ready & (POLLOUT | POLLERR))) {
      put_bit(write_out, fd);
      fd_ready = true;
    }
    /* Exceptional conditions are not modeled; the set stays empty. */
    if (fd_ready) ++ready_count;
  }
  if (!materialize) return ready_count;
  const pid_t pid = ptmc_state.pids[ptmc_state.cursor];
  if (has_read && !guest_write_exact(pid, reinterpret_cast<void*>(readfds), read_out, bytes))
    return -EFAULT;
  if (has_write && !guest_write_exact(pid, reinterpret_cast<void*>(writefds), write_out, bytes))
    return -EFAULT;
  if (has_except && !guest_write_exact(pid, reinterpret_cast<void*>(exceptfds), except_out, bytes))
    return -EFAULT;
  return ready_count;
}

long emu_select_scan(int nfds, uintptr_t readfds, uintptr_t writefds,
                     uintptr_t exceptfds) {
  return select_scan_impl(nfds, readfds, writefds, exceptfds, true);
}

long emu_select_ready(int nfds, uintptr_t readfds, uintptr_t writefds,
                      uintptr_t exceptfds) {
  return select_scan_impl(nfds, readfds, writefds, exceptfds, false);
}

long emu_select_clear(int nfds, uintptr_t readfds, uintptr_t writefds,
                      uintptr_t exceptfds) {
  const int bytes = select_bytes(nfds);
  if (bytes == 0) return 0;
  const pid_t pid = ptmc_state.pids[ptmc_state.cursor];
  unsigned char empty[select_set_bytes] = {};
  for (uintptr_t pointer : {readfds, writefds, exceptfds})
    if (pointer &&
        !guest_write_exact(pid, reinterpret_cast<void*>(pointer), empty, bytes))
      return -EFAULT;
  return 0;
}

static bool write_poll_revents(pid_t pid, struct pollfd* fds,
                               const std::vector<pollfd>& entries) {
  // Linux put_user(u16) cannot leave a prefix on a cross-page fault, whereas
  // process_vm_writev can. Ordinary within-page stores need no maps lookup.
  // All carriers are stopped; reuse one mapping read for every crossing scalar.
  std::vector<maps_item> maps;
  // Linux writes only revents, leaving fd/events untouched even for aliases.
  for (size_t i=0;i<entries.size();++i) {
    const auto address=reinterpret_cast<uintptr_t>(fds)+i*sizeof(pollfd)+offsetof(pollfd,revents);
    if (address%4096==4095) {
      if (maps.empty()) {
        auto file=fileutils::open_cfile("/proc/"+std::to_string(pid)+"/maps","r");
        if (!file) throw std::runtime_error("Cannot inspect poll scalar mappings");
        get_maps_item(maps,file.get());
        if (ferror(file.get()) || maps.empty()) throw std::runtime_error("Cannot read poll scalar mappings");
      }
      auto cursor=address;
      for (const auto& map:maps) {
        if (map.end<=cursor) continue;
        if (map.start>cursor || map.flags[1]!='w') break;
        cursor=std::min<uint64_t>(map.end,address+sizeof(short));
        if (cursor==address+sizeof(short)) break;
      }
      if (cursor!=address+sizeof(short)) return false;
    }
    if (!guest_write_exact(pid,reinterpret_cast<void*>(address),&entries[i].revents,sizeof(short))) return false;
  }
  return true;
}

static long poll_scan_impl(struct pollfd* fds, uint32_t count, bool materialize) {
  // Explicit staging bound, not a fabricated guest resource-limit error.
  if (count > 65536) throw std::runtime_error("poll descriptor count exceeds model limit");
  std::vector<pollfd> entries(count);
  const pid_t pid=ptmc_state.pids[ptmc_state.cursor];
  if (count && !guest_read_exact(pid,fds,entries.data(),entries.size()*sizeof(pollfd))) return -EFAULT;
  int result=0;
  auto& manager=descriptors();
  for (auto& entry:entries) {
    entry.revents=0;
    if (entry.fd<0) continue;
    if (!manager.is_allocated(entry.fd)) entry.revents=POLLNVAL;
    else {
      uint32_t ready=0;
      const auto type=manager.get_fd_type(entry.fd);
      if (type==FdType::FILE || type==FdType::STDIO) {
        require_file(entry.fd);
        ready=POLLIN|POLLOUT|POLLRDNORM|POLLWRNORM;
      } else if (type==FdType::EPOLL) {
        if (network().epoll_ready(entry.fd,ptmc_state.cursor)) ready=POLLIN|POLLRDNORM;
      } else if (type==FdType::EVENTFD) {
        const auto* event=files().get_eventfd(entry.fd);
        if (!event) throw std::runtime_error("Eventfd descriptor has no counter payload");
        if (event->counter!=0) ready|=POLLIN|POLLRDNORM;
        if (event->counter!=UINT64_MAX) ready|=POLLOUT|POLLWRNORM;
      } else {
        ready=network().ready_events(entry.fd,ptmc_state.cursor);
        if (type==FdType::SOCKET) {
          const auto* socket=network().get_socket(entry.fd);
          if (!socket) throw std::runtime_error("Socket descriptor has no payload");
          if (socket->type==SOCK_STREAM && !socket->connected && !socket->listening)
            ready|=POLLOUT|POLLHUP;
        } else if (type==FdType::PIPE) {
          const int key=files().pipe_fds_.at(entry.fd);
          const auto& pipe=files().pipes_.at(std::abs(key));
          if (key>0 && pipe.buffer.empty()) ready&=~POLLIN;
          if (key<0 && pipe.buffer.size()<FileSystemState::pipe_capacity) ready|=POLLOUT;
        } else throw std::runtime_error("Unsupported poll descriptor kind");
        if (ready&POLLIN) ready|=POLLRDNORM;
        if (ready&POLLOUT) ready|=POLLWRNORM;
      }
      entry.revents=static_cast<short>(ready & (static_cast<unsigned short>(entry.events)|POLLERR|POLLHUP));
    }
    if (entry.revents) ++result;
  }
  if (materialize && !write_poll_revents(pid,fds,entries)) return -EFAULT;
  return result;
}

long emu_poll(struct pollfd* fds, uint32_t count, int timeout) {
  if (timeout != 0) throw std::runtime_error("Blocking poll is not modeled");
  return poll_scan_impl(fds,count,true);
}

long emu_poll_ready(struct pollfd* fds, uint32_t count) {
  return poll_scan_impl(fds,count,false);
}

long emu_poll_clear(struct pollfd* fds, uint32_t count) {
  if (count > 65536) throw std::runtime_error("poll descriptor count exceeds model limit");
  std::vector<pollfd> entries(count);
  const pid_t pid=ptmc_state.pids[ptmc_state.cursor];
  return write_poll_revents(pid,fds,entries) ? 0 : -EFAULT;
}
