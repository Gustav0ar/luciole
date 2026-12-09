#include "operations/archive_provider_process.h"

#include "fs/gio_interop.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <fcntl.h>
#include <mutex>
#include <ranges>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <termios.h>
#include <thread>
#include <unistd.h>

namespace {
  using namespace luciole;
  using namespace luciole::archive_work;
  constexpr int terminalFd = 4;
  struct Limits {
    pid_t parent;
    rlim_t fileBytes, seconds;
  };
  void childSetup(gpointer data) {
    const auto& limits = *static_cast<const Limits*>(data);
    if (::prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || ::getppid() != limits.parent || ::setsid() < 0) {
      ::_exit(1);
    }
    if (::ioctl(terminalFd, TIOCSCTTY, 0) < 0 || ::close(terminalFd) < 0) {
      ::_exit(1);
    }
    const rlimit cpu{limits.seconds, limits.seconds}, file{limits.fileBytes, limits.fileBytes}, core{0, 0};
    // Preserve inherited resource policy; only bound payloads by their validated sizes and explicit deadlines.
    if ((limits.seconds != RLIM_INFINITY && ::setrlimit(RLIMIT_CPU, &cpu) < 0)
        || ::setrlimit(RLIMIT_FSIZE, &file) < 0
        || ::setrlimit(RLIMIT_CORE, &core) < 0) {
      ::_exit(1);
    }
  }
  struct Child {
    GioPtr<GSubprocess> process;
    bool reaped = false;
    ~Child() {
      if (process && !reaped) {
        g_subprocess_force_exit(process.get());
        (void)g_subprocess_wait(process.get(), nullptr, nullptr);
      }
    }
  };
  Fd privateTerminal(GSubprocessLauncher* launcher) {
    Fd master(::posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK));
    if (!master.valid() || ::grantpt(master.get()) < 0 || ::unlockpt(master.get()) < 0) {
      systemError(i18n::tr("archive.provider.password-channel-failed"));
    }
    const Fd slave(::ioctl(master.get(), TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC));
    termios attributes{};
    if (!slave.valid() || ::tcgetattr(slave.get(), &attributes) < 0) {
      systemError(i18n::tr("archive.provider.password-channel-failed"));
    }
    // Preserve literal password bytes while retaining newline-delimited input for getpass().
    // ECHO starts enabled only as a readiness signal; no secret is written until getpass disables it.
    ::cfmakeraw(&attributes);
    attributes.c_lflag |= ICANON | ECHO;
    for (const auto control : {VERASE, VKILL, VEOF, VEOL, VEOL2}) {
      attributes.c_cc[control] = _POSIX_VDISABLE;
    }
    if (::tcsetattr(slave.get(), TCSANOW, &attributes) < 0) {
      systemError(i18n::tr("archive.provider.password-channel-failed"));
    }
    const int descriptor = ::fcntl(slave.get(), F_DUPFD_CLOEXEC, terminalFd + 1);
    if (descriptor < 0) {
      systemError(i18n::tr("archive.provider.password-channel-failed"));
    }
    g_subprocess_launcher_take_fd(launcher, descriptor, terminalFd);
    return master;
  }
  struct TerminalPassword {
    int fd;
    std::string_view remaining;
    bool newline = true;

    // Legacy p7zip uses /dev/tty instead of stdin. Wait for getpass to disable echo and
    // flush pending input; writing earlier both risks echoing the password and losing it.
    bool sendWhenReady() {
      termios attributes{};
      if (::tcgetattr(fd, &attributes) < 0) {
        if (errno == EINTR) {
          return false;
        }
        if (errno == EIO) {
          return true; // The provider closed its terminal.
        }
        systemError(i18n::tr("archive.provider.password-pass-failed"));
      }
      if (attributes.c_lflag & ECHO) {
        return false;
      }
      while (!remaining.empty() || newline) {
        const auto bytes = remaining.empty() ? std::string_view("\n") : remaining;
        const auto count = ::write(fd, bytes.data(), bytes.size());
        if (count < 0 && (errno == EINTR || errno == EAGAIN)) {
          return false;
        }
        if (count < 0 && errno == EIO) {
          return true;
        }
        if (count <= 0) {
          systemError(i18n::tr("archive.provider.password-pass-failed"));
        }
        if (remaining.empty()) {
          newline = false;
        } else {
          remaining.remove_prefix(static_cast<std::size_t>(count));
        }
      }
      return true;
    }
  };
  void sendSecret(int fd, std::string_view bytes, const Work& work) {
    while (!bytes.empty()) {
      work.check();
      const auto count = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count < 0 && (errno == EPIPE || errno == ECONNRESET)) {
        return; // Classify an early provider exit after reaping it.
      }
      if (count <= 0) {
        systemError(i18n::tr("archive.provider.password-pass-failed"));
      }
      bytes.remove_prefix(static_cast<std::size_t>(count));
    }
  }
  bool copyOutput(Child& child, int output, std::uint64_t maximum, Work& work, bool probe) {
    std::array<char, 64U * 1024U> buffer{};
    std::uint64_t total = 0;
    std::string prefix;
    auto* stream = g_subprocess_get_stdout_pipe(child.process.get());
    while (true) {
      work.check();
      const auto count =
          g_input_stream_read(stream, buffer.data(), buffer.size(), gioCancellable(work.cancel), nullptr);
      if (count < 0) {
        work.check();
        throwFileError(FileErrorKind::Other, i18n::tr("archive.provider.output-read-failed"));
      }
      if (count == 0) {
        return false;
      }
      const auto bytes = static_cast<std::size_t>(count);
      if (bytes > maximum - total) {
        throwFileError(FileErrorKind::Unsupported, i18n::tr("archive.provider.output-limit"));
      }
      total += bytes;
      if (probe) {
        // Providers flush the initial prompt before reading input. Match only that preamble,
        // including a prompt split across reads, never a field or later diagnostic.
        for (const auto byte : std::span(buffer).first(bytes)) {
          if (prefix.empty() && byte == '\n') {
            continue;
          }
          prefix += byte;
          if (std::ranges::find(kArchiveProviderPasswordPrompts, prefix) != kArchiveProviderPasswordPrompts.end()) {
            return true;
          }
          if (!std::ranges::any_of(kArchiveProviderPasswordPrompts, [&](const auto prompt) {
                return prompt.starts_with(prefix);
              })) {
            probe = false;
            break;
          }
        }
      }
      std::size_t offset = 0;
      while (offset < bytes) {
        work.check();
        const auto written = ::write(output, buffer.data() + offset, bytes - offset);
        if (written < 0 && errno == EINTR) {
          continue;
        }
        if (written <= 0) {
          systemError(i18n::tr("archive.provider.output-write-failed"));
        }
        offset += static_cast<std::size_t>(written);
      }
    }
  }
  bool collect(Child& child, int output, std::uint64_t maximum, Work& work, std::optional<TerminalPassword> terminal) {
    struct State {
      std::mutex mutex;
      std::condition_variable condition;
      bool finished = false, cancelled = false;
      std::exception_ptr terminalFailure;
    } state;
    struct Disconnect {
      GCancellable* source;
      gulong id = 0;
      ~Disconnect() {
        if (id) {
          g_cancellable_disconnect(source, id);
        }
      }
    } cancellation{gioCancellable(work.cancel)};
    cancellation.id = g_cancellable_connect(
        cancellation.source, G_CALLBACK(+[](GCancellable*, gpointer data) {
          auto& state = *static_cast<State*>(data);
          {
            std::scoped_lock lock(state.mutex);
            state.cancelled = true;
          }
          state.condition.notify_one();
        }),
        &state, nullptr
    );
    std::thread watchdog([&] {
      std::unique_lock lock(state.mutex);
      const auto done = [&] { return state.finished || state.cancelled; };
      try {
        // Keep collecting stdout concurrently: providers may prompt while producing output.
        while (terminal && !done() && Clock::now() < work.deadline && !terminal->sendWhenReady()) {
          state.condition.wait_until(lock, std::min(work.deadline, Clock::now() + std::chrono::milliseconds(10)), done);
        }
      } catch (...) {
        state.terminalFailure = std::current_exception();
      }
      if (state.terminalFailure) {
        g_subprocess_force_exit(child.process.get());
        return;
      }
      if (work.deadline == Clock::time_point::max()) {
        state.condition.wait(lock, done);
      } else {
        state.condition.wait_until(lock, work.deadline, done);
      }
      if (!state.finished) {
        g_subprocess_force_exit(child.process.get());
      }
    });
    std::exception_ptr failure;
    bool passwordRequested = false;
    try {
      passwordRequested = copyOutput(child, output, maximum, work, !terminal);
      if (passwordRequested) {
        // No input (not even an empty line or EOF) reaches the provider before we stop it.
        g_subprocess_force_exit(child.process.get());
      }
      child.reaped = g_subprocess_wait(child.process.get(), nullptr, nullptr);
    } catch (...) {
      failure = std::current_exception();
      g_subprocess_force_exit(child.process.get());
      child.reaped = g_subprocess_wait(child.process.get(), nullptr, nullptr);
    }
    {
      std::scoped_lock lock(state.mutex);
      state.finished = true;
    }
    state.condition.notify_one();
    watchdog.join();
    if (failure) {
      std::rethrow_exception(failure);
    }
    work.check();
    if (state.terminalFailure) {
      std::rethrow_exception(state.terminalFailure);
    }
    if (!child.reaped) {
      throwFileError(FileErrorKind::Other, i18n::tr("archive.provider.wait-failed"));
    }
    return passwordRequested;
  }
} // namespace

std::optional<int> luciole::archive_work::runArchiveProvider(
    Input& input, Work& work, std::optional<std::string_view> password, std::span<const char* const> argv, int output,
    std::uint64_t outputLimit, std::uint64_t fileLimit
) {
  work.check();
  if (::ftruncate(output, 0) != 0 || ::lseek(output, 0, SEEK_SET) < 0) {
    systemError(i18n::tr("archive.provider.output-prepare-failed"));
  }
  Stage scratch;
  const GioPtr<GSubprocessLauncher> launcher(g_subprocess_launcher_new(
      static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDERR_SILENCE | G_SUBPROCESS_FLAGS_STDOUT_PIPE)
  ));
  g_subprocess_launcher_set_cwd(launcher.get(), scratch.path.c_str());
  g_subprocess_launcher_setenv(launcher.get(), "LC_ALL", "C.UTF-8", true);
  g_subprocess_launcher_setenv(launcher.get(), "TMPDIR", scratch.path.c_str(), true);
  int sockets[2]{};
  if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) {
    systemError(i18n::tr("archive.provider.password-channel-failed"));
  }
  const Fd sender(sockets[0]);
  g_subprocess_launcher_take_stdin_fd(launcher.get(), sockets[1]);
  const auto terminal = privateTerminal(launcher.get());
  const auto source = input.duplicateSingle();
  const int descriptor = ::fcntl(source.get(), F_DUPFD_CLOEXEC, 4);
  if (descriptor < 0) {
    systemError(i18n::tr("archive.provider.source-pass-failed"));
  }
  g_subprocess_launcher_take_fd(launcher.get(), descriptor, 3);
  rlim_t seconds = RLIM_INFINITY;
  if (work.deadline != Clock::time_point::max()) {
    const auto remaining = std::chrono::duration_cast<std::chrono::seconds>(work.deadline - Clock::now()).count();
    seconds = static_cast<rlim_t>(std::max<std::int64_t>(1, remaining + 1));
  }
  Limits limits{::getpid(), static_cast<rlim_t>(fileLimit), seconds};
  g_subprocess_launcher_set_child_setup(launcher.get(), childSetup, &limits, nullptr);
  Child child{GioPtr<GSubprocess>(g_subprocess_launcher_spawnv(launcher.get(), argv.data(), nullptr))};
  if (!child.process) {
    throwFileError(FileErrorKind::Unavailable, i18n::tr("archive.provider.start-failed"));
  }
  std::optional<TerminalPassword> terminalPassword;
  if (password) {
    sendSecret(sender.get(), *password, work);
    sendSecret(sender.get(), "\n", work);
    (void)::shutdown(sender.get(), SHUT_WR);
    terminalPassword.emplace(terminal.get(), *password);
  }
  const bool passwordRequested = collect(child, output, outputLimit, work, terminalPassword);
  input.unchanged();
  if (passwordRequested) {
    return std::nullopt;
  }
  if (g_subprocess_get_if_signaled(child.process.get())) {
    if (g_subprocess_get_term_sig(child.process.get()) == SIGXFSZ) {
      throwFileError(FileErrorKind::Unsupported, i18n::tr("archive.provider.data-oversize"));
    }
    throwFileError(FileErrorKind::Other, i18n::tr("archive.provider.terminated"));
  }
  const auto status = g_subprocess_get_exit_status(child.process.get());
  return status;
}
