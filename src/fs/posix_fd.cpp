#include "fs/posix_fd.h"

#include "fs/file_error.h"
#include "i18n/i18n.h"

#include <cerrno>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <sys/resource.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

luciole::Fd::~Fd() {
  if (m_fd >= 0) {
    ::close(m_fd);
  }
}

luciole::Fd::Fd(Fd&& other) noexcept : m_fd(std::exchange(other.m_fd, -1)) {}

luciole::Fd& luciole::Fd::operator=(Fd&& other) noexcept {
  if (this != &other) {
    if (m_fd >= 0) {
      ::close(m_fd);
    }
    m_fd = std::exchange(other.m_fd, -1);
  }
  return *this;
}

int luciole::Fd::close() { return ::close(std::exchange(m_fd, -1)); }

luciole::Fd luciole::checkedFd(int fd) {
  if (fd < 0) {
    throwErrno(errno);
  }
  return Fd(fd);
}

struct stat luciole::statFd(int fd) {
  struct stat value{};
  if (::fstat(fd, &value) != 0) {
    throwErrno(errno);
  }
  return value;
}

bool luciole::sameMount(int first, int second) {
  const auto mount = [](int fd) {
    struct statx value{};
    if (::statx(fd, "", AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW, STATX_MNT_ID, &value) != 0
        || (value.stx_mask & STATX_MNT_ID) == 0) {
      throwFileError(FileErrorKind::Unsupported, i18n::tr("permissions.fd.mount-boundary-unknown"));
    }
    return value.stx_mnt_id;
  };
  return mount(first) == mount(second);
}

bool luciole::sameIdentity(const struct stat& a, const struct stat& b) {
  return a.st_dev == b.st_dev && a.st_ino == b.st_ino && (a.st_mode & S_IFMT) == (b.st_mode & S_IFMT);
}

bool luciole::sameFileRevision(const struct stat& a, const struct stat& b) {
  return sameIdentity(a, b)
      // Directory index allocation can change without a namespace edit (for example on NTFS-3G).
      && (S_ISDIR(a.st_mode) || a.st_size == b.st_size)
      && a.st_mode == b.st_mode
      && a.st_uid == b.st_uid
      && a.st_gid == b.st_gid
      && a.st_nlink == b.st_nlink
      && a.st_mtim.tv_sec == b.st_mtim.tv_sec
      && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec
      && a.st_ctim.tv_sec == b.st_ctim.tv_sec
      && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}

struct stat luciole::statUnlinked(int parent, int pinned, const struct stat& before) {
  struct statfs filesystem{};
  const bool nfs = ::fstatfs(parent, &filesystem) == 0 && filesystem.f_type == NFS_SUPER_MAGIC;
  struct stat after{};
  if (::fstat(pinned, &after) != 0) {
    // Some FUSE drivers discard an O_PATH handle with its last name; NFS drops removed folders.
    const bool removed = (nfs && errno == ESTALE && S_ISDIR(before.st_mode))
        || (filesystem.f_type == FUSE_SUPER_MAGIC
            && (errno == ENOENT || errno == ESTALE)
            && (S_ISDIR(before.st_mode) || before.st_nlink == 1));
    if (!removed) {
      throwErrno(errno);
    }
    after = before;
    after.st_nlink = 0;
    return after;
  }
  if (nfs && after.st_nlink == before.st_nlink && after.st_nlink > 0) {
    after.st_nlink = S_ISDIR(after.st_mode) ? 0 : after.st_nlink - 1;
  }
  return after;
}

int luciole::renameNoReplace(int fromDir, const char* from, int toDir, const char* to) {
  if (::syscall(SYS_renameat2, fromDir, from, toDir, to, RENAME_NOREPLACE) == 0) {
    return 0;
  }
  if (errno != EINVAL && errno != EOPNOTSUPP && errno != ENOSYS) {
    return -1;
  }
  struct stat item{};
  if (::fstatat(fromDir, from, &item, AT_SYMLINK_NOFOLLOW) != 0) {
    return -1;
  }
  // Claim the name with an exclusive placeholder of the item's kind, then rename over it. A real rename keeps
  // the inode and every open handle, which some FUSE drivers drop when a hard link replaces the old name.
  const bool folder = S_ISDIR(item.st_mode);
  struct stat claim{};
  // Removing a folder placeholder is always safe: AT_REMOVEDIR refuses a folder another program filled.
  const auto failClaimedFolder = [&] {
    const int error = errno;
    (void)::unlinkat(toDir, to, AT_REMOVEDIR);
    errno = error;
    return -1;
  };
  if (folder) {
    if (::mkdirat(toDir, to, 0700) != 0) {
      return -1;
    }
    if (::fstatat(toDir, to, &claim, AT_SYMLINK_NOFOLLOW) != 0) {
      return failClaimedFolder();
    }
  } else {
    Fd placeholder(::openat(toDir, to, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!placeholder.valid() || ::fstat(placeholder.get(), &claim) != 0) {
      return -1;
    }
    (void)placeholder.close();
  }
  // A placeholder that was replaced, written or filled belongs to another program now; leave it and fail.
  // shortcut: a writer acting between this check and the rename still loses its item; these mounts offer no
  // atomic primitive, and only a program touching a name created microseconds earlier can hit it.
  struct stat current{};
  if (::fstatat(toDir, to, &current, AT_SYMLINK_NOFOLLOW) != 0) {
    return folder ? failClaimedFolder() : -1;
  }
  if (!sameFileRevision(claim, current)) {
    errno = EEXIST;
    return -1;
  }
  if (::renameat(fromDir, from, toDir, to) == 0) {
    return 0;
  }
  const int error = errno;
  if (::fstatat(toDir, to, &current, AT_SYMLINK_NOFOLLOW) == 0 && sameFileRevision(claim, current)) {
    (void)::unlinkat(toDir, to, folder ? AT_REMOVEDIR : 0);
  }
  errno = error;
  return -1;
}

int luciole::renameExchange(int fromDir, const char* from, int toDir, const char* to) {
  return static_cast<int>(::syscall(SYS_renameat2, fromDir, from, toDir, to, RENAME_EXCHANGE));
}

bool luciole::sameRenamedRevision(const struct stat& before, const struct stat& after, bool exchanged) {
  auto expected = before;
  expected.st_ctim = after.st_ctim;
  if (exchanged && S_ISDIR(before.st_mode)) {
    expected.st_mtim = after.st_mtim;
  }
  return sameFileRevision(expected, after);
}

void luciole::raiseFileDescriptorLimit() {
  struct rlimit limit{};
  if (::getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur < limit.rlim_max) {
    limit.rlim_cur = limit.rlim_max;
    (void)::setrlimit(RLIMIT_NOFILE, &limit);
  }
}
