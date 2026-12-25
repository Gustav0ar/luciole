#include "event_loop/glib_poll_source.h"
#include "fs/atomic_file.h"
#include "operations/create_service.h"
#include "operations/rename_service.h"
#include "operations/transfer_copy.h"
#include "operations/transfer_service.h"
#include "operations/transfer_writeback.h"
#include "test_check.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <print>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
  namespace fs = std::filesystem;

  struct Fixture {
    fs::path root;
    Fixture() {
      auto pattern = (fs::temp_directory_path() / "luciole-rename-refusal-XXXXXX").native();
      TEST_CHECK(::mkdtemp(pattern.data()) != nullptr);
      root = pattern;
    }
    ~Fixture() {
      std::error_code ignored;
      fs::remove_all(root, ignored);
    }
  };

  std::string read(const fs::path& path) {
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), {}};
  }

  luciole::Location location(const fs::path& path) { return luciole::Location::fromPath(path.native()); }

  class Pump {
  public:
    void until(const auto& done) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      std::vector<pollfd> fds;
      while (!done()) {
        TEST_CHECK(std::chrono::steady_clock::now() < deadline);
        fds.clear();
        const auto first = m_source.addPollFds(fds);
        TEST_CHECK(::poll(fds.data(), fds.size(), 1) >= 0);
        m_source.dispatch(fds, first);
      }
    }

  private:
    GlibPollSource m_source;
  };

  // Creating and renaming publish through renameNoReplace(), which falls back when the mount refuses its flag.
  void testCreateAndRename(Pump& pump) {
    Fixture f;
    luciole::CreateService create;
    TEST_CHECK(create.prepare(location(f.root), luciole::CreateKind::Folder));
    pump.until([&] { return !create.busy(); });
    TEST_CHECK(create.create("folder"));
    pump.until([&] { return !create.busy(); });
    TEST_CHECK(create.snapshot().status == luciole::CreateStatus::Succeeded && fs::is_directory(f.root / "folder"));

    std::ofstream(f.root / "item") << "original";
    luciole::RenameService rename;
    TEST_CHECK(rename.prepare(location(f.root / "item")));
    pump.until([&] { return !rename.busy(); });
    TEST_CHECK(rename.rename("renamed"));
    pump.until([&] { return !rename.busy(); });
    TEST_CHECK(rename.snapshot().status == luciole::RenameStatus::Succeeded);
    TEST_CHECK(read(f.root / "renamed") == "original" && !fs::exists(f.root / "item"));
    // Undo renames back through the same fallback.
    TEST_CHECK(rename.replay(rename.takeReceipt()));
    pump.until([&] { return !rename.busy(); });
    TEST_CHECK(read(f.root / "item") == "original" && !fs::exists(f.root / "renamed"));
  }

  // Replace needs an atomic exchange, which has no fallback; new names publish normally.
  void testTransfer(Pump& pump, luciole::TransferAction action, bool replace) {
    Fixture f;
    const auto source = f.root / "item";
    const auto destination = f.root / "destination";
    const auto target = destination / "item";
    fs::create_directory(destination);
    std::ofstream(source) << "incoming";
    if (replace) {
      std::ofstream(target) << "previous";
    }
    luciole::TransferService transfer;
    TEST_CHECK(transfer.start({{location(source)}, location(destination), action}));
    if (replace) {
      pump.until([&] { return transfer.conflict() || !transfer.busy(); });
      const auto conflict = transfer.conflict();
      TEST_CHECK(conflict && transfer.resolve(conflict->id, luciole::TransferConflictChoice::Replace));
    }
    pump.until([&] { return !transfer.busy(); });
    TEST_CHECK(transfer.results().size() == 1);
    const auto& result = transfer.results()[0];
    if (replace) {
      TEST_CHECK(result.outcome == luciole::TransferOutcome::Failed);
      TEST_CHECK(result.error && result.error->kind == luciole::FileErrorKind::Unsupported);
      TEST_CHECK(read(source) == "incoming" && read(target) == "previous");
      return;
    }
    const bool move = action == luciole::TransferAction::Move;
    TEST_CHECK(result.outcome == (move ? luciole::TransferOutcome::Moved : luciole::TransferOutcome::Copied));
    TEST_CHECK(read(target) == "incoming" && fs::exists(source) != move);
  }

  // Moves and copies keep their Undo and Redo, which also publish through the fallback.
  void testHistory(Pump& pump, luciole::TransferAction action) {
    Fixture f;
    const auto destination = f.root / "destination";
    fs::create_directories(f.root / "folder/nested");
    fs::create_directory(destination);
    std::ofstream(f.root / "folder/nested/data") << "payload";
    std::ofstream(f.root / "file") << "file";
    const bool move = action == luciole::TransferAction::Move;
    luciole::TransferService transfer;
    transfer.useOperationHistory();
    const auto run = [&](const auto& start) {
      TEST_CHECK(start());
      pump.until([&] { return !transfer.busy(); });
      for (const auto& result : transfer.results()) {
        TEST_CHECK(!result.error);
      }
    };
    const auto published = [&] {
      TEST_CHECK(read(destination / "folder/nested/data") == "payload" && read(destination / "file") == "file");
      TEST_CHECK(fs::exists(f.root / "file") != move);
    };
    run([&] {
      return transfer.start({{location(f.root / "folder"), location(f.root / "file")}, location(destination), action});
    });
    published();
    run([&] { return move ? transfer.replay(transfer.receipt()) : transfer.replayCopy(transfer.copyReceipt()); });
    TEST_CHECK(fs::is_empty(destination) && read(f.root / "folder/nested/data") == "payload");
    run([&] { return move ? transfer.replay(transfer.receipt()) : transfer.replayCopy(transfer.copyReceipt()); });
    published();
  }

  // NTFS refuses Windows-invalid names, so they are rewritten at every depth.
  void testPortableNames(Pump& pump) {
    Fixture f;
    const auto destination = f.root / "destination";
    fs::create_directory(destination);
    struct statx mount{};
    TEST_CHECK(::statx(AT_FDCWD, destination.c_str(), AT_STATX_DONT_SYNC, STATX_MNT_ID, &mount) == 0);
    const luciole::transfer::WritebackOps ops{.mountinfo = [&] {
      return std::format("{} 1 7:0 / /media/DATA rw - fuseblk /dev/loop0 rw\n", mount.stx_mnt_id);
    }};
    fs::create_directories(f.root / "02:11/sub?");
    std::ofstream(f.root / "02:11/sub?/a<b>.") << "payload";
    luciole::TransferService transfer(ops);
    TEST_CHECK(transfer.start({{location(f.root / "02:11")}, location(destination), luciole::TransferAction::Copy}));
    pump.until([&] { return !transfer.busy(); });
    TEST_CHECK(read(destination / "02_11/sub_/a_b__") == "payload");

    std::atomic<std::uint64_t> bytes{0};
    luciole::transfer::CopyWork work({}, bytes);
    TEST_CHECK(work.target("a:b. ") == "a:b. ");
    work.portableNames = true;
    TEST_CHECK(work.target("a:b. ") == "a_b_");
    TEST_CHECK(work.target("x\t|\"*\\") == "x_____");
    TEST_CHECK(work.target("   ") == "   ");
    TEST_CHECK(work.target("plain.txt") == "plain.txt");
  }

  // Another writer claims the name while Luciole is still staging the file.
  void testRacingWriter(Pump& pump) {
    Fixture f;
    const auto source = f.root / "efi.zip";
    const auto destination = f.root / "destination";
    const auto target = destination / "efi.zip";
    fs::create_directory(destination);
    std::ofstream(source) << "incoming";
    const luciole::transfer::WritebackOps ops{.closeFd = [&](luciole::Fd& file) {
      std::ofstream(target) << "other writer";
      return file.close();
    }};
    luciole::TransferService racing(ops);
    TEST_CHECK(racing.start({{location(source)}, location(destination), luciole::TransferAction::Copy}));
    pump.until([&] { return racing.conflict() || !racing.busy(); });
    const auto conflict = racing.conflict();
    TEST_CHECK(conflict && racing.resolve(conflict->id, luciole::TransferConflictChoice::KeepBoth));
    pump.until([&] { return !racing.busy(); });
    TEST_CHECK(racing.results().front().outcome == luciole::TransferOutcome::Copied);
    TEST_CHECK(read(target) == "other writer" && read(destination / "efi (1).zip") == "incoming");
    TEST_CHECK(read(source) == "incoming");
  }

  void testPrivateFileCreation() {
    Fixture f;
    const auto path = f.root / "settings.toml";
    const auto result =
        luciole::updateTextFileAtomic(path, [](const auto&) -> std::expected<std::optional<std::string>, std::string> {
          return "new";
        });
    TEST_CHECK(result.state == luciole::AtomicWriteState::Durable && read(path) == "new");
  }
} // namespace

int main() {
  try {
    Pump pump;
    testCreateAndRename(pump);
    for (const auto action : {luciole::TransferAction::Copy, luciole::TransferAction::Move}) {
      testTransfer(pump, action, false);
      testTransfer(pump, action, true);
      testHistory(pump, action);
    }
    testPortableNames(pump);
    testRacingWriter(pump);
    testPrivateFileCreation();
    std::println("rename refusal checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "rename refusal test: {}", error.what());
    return 1;
  }
}
