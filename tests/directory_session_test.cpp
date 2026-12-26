#include "event_loop/glib_poll_source.h"
#include "fs/directory_session.h"
#include "fs/entry_access.h"
#include "fs/file_query.h"
#include "fs/gio_interop.h"
#include "fs/native_listing.h"
#include "fs/recursive_search.h"
#include "test_check.h"
#include "timestamp_fixture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <linux/magic.h>
#include <memory>
#include <mutex>
#include <print>
#include <source_location>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
  using namespace std::chrono_literals;
  using luciole::DirectorySession;
  using luciole::DirectoryStatus;
  using luciole::Location;
  namespace fs = std::filesystem;

  struct Fixture {
    fs::path path;
    Fixture() {
      GError* error = nullptr;
      const luciole::GString directory(g_dir_make_tmp("luciole-test-XXXXXX", &error));
      if (!directory) {
        const std::string message(error->message);
        g_error_free(error);
        throw std::runtime_error(message);
      }
      path = directory.get();
    }
    ~Fixture() {
      std::error_code ignored;
      fs::remove_all(path, ignored);
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;

    void write(const std::string& name, const std::string& contents = "data") const {
      std::ofstream file(path / name);
      file << contents;
      TEST_CHECK(file.good());
    }
    Location location() const { return Location::fromPath(path.native()); }
  };

  class Pump {
  public:
    // Reports the caller on timeout, so a CI-only stall names the wait that never finished.
    void until(const std::function<bool()>& done, std::source_location caller = std::source_location::current()) {
      const auto deadline = std::chrono::steady_clock::now() + 5s;
      while (!done()) {
        luciole::test::check(std::chrono::steady_clock::now() < deadline, "pump.until deadline", caller);
        once();
      }
    }

    void once() {
      std::vector<pollfd> fds;
      const auto start = m_source.addPollFds(fds);
      const int requested = m_source.pollTimeoutMs();
      const int timeout = requested < 0 ? 20 : std::min(requested, 20);
      TEST_CHECK(::poll(fds.data(), fds.size(), timeout) >= 0);
      m_source.dispatch(fds, start);
    }

  private:
    GlibPollSource m_source;
  };

  const luciole::DirectoryEntry& entry(const DirectorySession& session, const std::string& name) {
    const auto& entries = session.snapshot().entries;
    const auto it = std::ranges::find(entries, name, &luciole::DirectoryEntry::name);
    TEST_CHECK(it != entries.end());
    return *it;
  }

  bool hasEntry(const DirectorySession& session, const std::string& name) {
    return std::ranges::find(session.snapshot().entries, name, &luciole::DirectoryEntry::name)
        != session.snapshot().entries.end();
  }

  // Whether the published entry at name is a link known to lead to a folder.
  bool linksToDirectory(const DirectorySession& session, std::string_view name) {
    const auto& entries = session.snapshot().entries;
    for (std::size_t i = 0; i < entries.size(); ++i) {
      if (entries.brief(i).name == name) {
        return entries.brief(i).linksToDirectory;
      }
    }
    return false;
  }

  // The icon GIO's local backend gives the item at path, without following a link.
  luciole::FileIconSource gioIcon(const luciole::Location& location) {
    const auto file = luciole::gioFile(location);
    const luciole::GioPtr<GFileInfo> info(g_file_query_info(
        file.get(),
        G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_ICON
                                       "," G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, nullptr, nullptr
    ));
    TEST_CHECK(info);
    return luciole::readFileIcon(info.get(), location);
  }

  // Ready, with sniffed content types published.
  void
  ready(Pump& pump, const DirectorySession& session, std::source_location caller = std::source_location::current()) {
    pump.until(
        [&session] {
          return session.snapshot().status != DirectoryStatus::Loading && !session.snapshot().contentTypesPending;
        },
        caller
    );
    TEST_CHECK(session.snapshot().status == DirectoryStatus::Ready);
  }

  void testLocations() {
    const std::string bytes = "/tmp/a space#%\n" + std::string(1, static_cast<char>(0xFF));
    const auto location = Location::fromPath(bytes);
    TEST_CHECK(location.nativePath() == bytes);
    TEST_CHECK(location.uri().contains("%23%25%0A%FF"));
    TEST_CHECK(Location::fromUri(location.uri()) == location);
    const auto remote = Location::fromUri("sftp://example.test/folder%20name");
    TEST_CHECK(!remote.nativePath());
    for (const auto& invalid :
         std::vector<std::string>{"relative/path", "file:///bad%xy", std::string("file:///bad\0tail", 17)}) {
      bool rejected = false;
      try {
        (void)Location::fromUri(invalid);
      } catch (const std::invalid_argument&) {
        rejected = true;
      }
      TEST_CHECK(rejected);
    }
  }

  // Local listings derive icons and child locations themselves; both must equal what GIO reports.
  void testLocalIconsAndLocations(Pump& pump, const fs::path& profile) {
    const auto home = profile / "home";
    TEST_CHECK(home.native() == g_get_home_dir());
    for (const auto* folder : {"Desktop", "Docs", "ordinary", "Pictures"}) {
      fs::create_directories(home / folder);
    }
    const auto write = [&](const std::string& name, const std::string& contents) {
      std::ofstream file(home / name, std::ios::binary);
      file << contents;
      TEST_CHECK(file.good());
    };
    write("notes.txt", "text");
    write("more.txt", "more text");
    write("empty", "");
    write("picture", std::string("\x89PNG\r\n\x1a\n", 8) + std::string(64, '\0'));
    write("launcher.desktop", "[Desktop Entry]\nType=Application\nName=Test\nExec=true\n");
    write("a space#%\n" + std::string(1, static_cast<char>(0xFF)), "raw");
    write("ünï côdé.txt", "unicode");
    fs::create_symlink("notes.txt", home / "link");
    fs::create_symlink("missing", home / "broken");
    fs::create_directory_symlink(home / "Docs", profile / "docs-link");

    DirectorySession session;
    std::size_t special = 0;
    for (const auto& folder : {profile, home}) {
      session.open(Location::fromPath(folder.native()));
      ready(pump, session);
      for (const auto& entry : session.snapshot().entries) {
        // Links show their target's icon once the icon pass runs; testCustomIcons() checks them.
        if (entry.symlink) {
          continue;
        }
        const auto location = entry.location();
        const auto expected = gioIcon(location);
        TEST_CHECK(entry.icon && *entry.icon == expected);
        special += expected.names.front().starts_with("user-") || expected.names.front().starts_with("folder-");
        TEST_CHECK(Location::fromUri(location.uri()) == location);
        TEST_CHECK(Location::fromPath((folder / entry.name).native()) == location);
      }
    }
    // Home, Desktop, Docs and Pictures; equal artwork is stored once.
    TEST_CHECK(special == 4);
    TEST_CHECK(entry(session, "notes.txt").icon == entry(session, "more.txt").icon);
    TEST_CHECK(entry(session, "notes.txt").icon != entry(session, "ordinary").icon);
    TEST_CHECK(entry(session, "launcher.desktop").icon->desktopFile == (home / "launcher.desktop").native());
    session.open(Location::fromPath(profile.native()));
    ready(pump, session);
    pump.until([&] { return linksToDirectory(session, "docs-link"); });
    TEST_CHECK(*entry(session, "docs-link").icon == gioIcon(Location::fromPath((home / "ordinary").native())));
  }

  // The icon's first themed name, or its image path.
  std::string iconName(const DirectorySession& session, const std::string& name) {
    const auto& icon = entry(session, name).icon;
    if (!icon) {
      return {};
    }
    return icon->filePath.empty() ? icon->names.front() : icon->filePath;
  }

  // Folders show their .directory Icon=, links their target's icon; both follow changes after a refresh, in plain
  // listings and in catalogues, whose rows take the icon with their facts.
  void testCustomIcons(Pump& pump, bool catalogue) {
    const Fixture fixture;
    for (const auto* folder : {"themed", "image", "relative", "plain"}) {
      fs::create_directory(fixture.path / folder);
    }
    fixture.write("themed/.directory", "[Desktop Entry]\nIcon=folder-cloud\n");
    fixture.write("image/.directory", "[Desktop Entry]\nIcon=/usr/share/pixmaps/cloud.png\n");
    fixture.write("relative/.directory", "[Desktop Entry]\nIcon=icons/cloud.png\n");
    fixture.write("notes.txt", "text");
    fs::create_symlink("notes.txt", fixture.path / "file-link");
    fs::create_directory_symlink("themed", fixture.path / "folder-link");
    fs::create_directory_symlink("plain", fixture.path / "plain-link");
    fs::create_symlink("missing", fixture.path / "broken");
    if (catalogue) {
      for (int i = 0; i < 600; ++i) {
        fixture.write(std::format("filler{}", i), "");
      }
    }
    DirectorySession session;
    session.setCatalogueEnabled(catalogue);
    session.open(fixture.location());
    ready(pump, session);
    TEST_CHECK(session.snapshot().entries.isCatalogue() == catalogue);
    const auto known = [&] {
      const auto& entries = session.snapshot().entries;
      bool all = true;
      for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto name = entries.brief(i).name;
        if (!name.starts_with("filler") && !entries.known(i)) {
          session.requestMetadata(i, entries.brief(i).id, luciole::EntryDetails::All);
          all = false;
        }
      }
      return all;
    };
    pump.until([&] { return known() && iconName(session, "themed") == "folder-cloud"; });
    pump.until([&] { return known() && iconName(session, "file-link") == iconName(session, "notes.txt"); });
    TEST_CHECK(entry(session, "themed").icon->names == (std::vector<std::string>{"folder-cloud", "folder"}));
    TEST_CHECK(iconName(session, "image") == "/usr/share/pixmaps/cloud.png");
    // A relative Icon= path is refused, so that folder keeps the plain folder icon.
    TEST_CHECK(iconName(session, "relative") == iconName(session, "plain"));
    // A link to a folder takes that folder's own icon; a dangling link keeps the link icon.
    TEST_CHECK(iconName(session, "folder-link") == "folder-cloud");
    TEST_CHECK(iconName(session, "plain-link") == iconName(session, "plain"));
    TEST_CHECK(iconName(session, "broken") == "inode-symlink");
    // Removing the .directory restores the folder icon once the folder is listed again.
    fs::remove(fixture.path / "themed/.directory");
    session.refresh();
    pump.until([&] { return known() && iconName(session, "themed") == iconName(session, "plain"); });
    pump.until([&] { return known() && iconName(session, "folder-link") == iconName(session, "plain"); });
  }

  // A folder with many subfolders reads their icons in slices; folders and the links after them all get theirs.
  void testIconPassSlices(Pump& pump) {
    const Fixture fixture;
    for (int i = 0; i < 12000; ++i) {
      fs::create_directory(fixture.path / std::format("dir{:05}", i));
    }
    fs::create_directory(fixture.path / "zz-last");
    fixture.write("zz-last/.directory", "[Desktop Entry]\nIcon=folder-cloud\n");
    fs::create_directory_symlink("zz-last", fixture.path / "aa-link");
    DirectorySession session;
    session.setCatalogueEnabled(true);
    session.open(fixture.location());
    ready(pump, session);
    TEST_CHECK(session.snapshot().entries.isCatalogue());
    std::size_t last = 0, link = 0;
    for (std::size_t i = 0; i < session.snapshot().entries.size(); ++i) {
      const auto name = session.snapshot().entries.brief(i).name;
      last = name == "zz-last" ? i : last;
      link = name == "aa-link" ? i : link;
    }
    const auto icon = [&](std::size_t index) -> std::string {
      const auto& entries = session.snapshot().entries;
      if (const auto* known = entries.known(index); known && known->icon) {
        return known->icon->names.front();
      }
      session.requestMetadata(index, entries.brief(index).id, luciole::EntryDetails::All);
      return {};
    };
    pump.until([&] { return icon(last) == "folder-cloud" && icon(link) == "folder-cloud"; });
  }

  // A name whose folder is replaced by a file loses the folder's icon, even when no folder or link is left to read.
  void testIconsDropWithFolder(Pump& pump) {
    const Fixture fixture;
    fs::create_directory(fixture.path / "x");
    fixture.write("x/.directory", "[Desktop Entry]\nIcon=folder-cloud\n");
    fixture.write("notes.txt", "text");
    DirectorySession session;
    session.open(fixture.location());
    ready(pump, session);
    pump.until([&] { return iconName(session, "x") == "folder-cloud"; });
    fs::remove_all(fixture.path / "x");
    fixture.write("x", "text");
    session.refresh();
    pump.until([&] {
      return hasEntry(session, "x")
          && entry(session, "x").type == luciole::FileType::Regular
          && iconName(session, "x") == iconName(session, "notes.txt");
    });
  }

  void testContentTypes(Pump& pump) {
    Fixture fixture;
    fixture.write(".bash_history", "cd Documents\nprintf hello\n");
    fixture.write("extensionless", "ordinary text without an extension\n");
    fixture.write("binary", std::string("\0\1\2\3\0\xff", 6));
    fixture.write(
        "launcher.desktop", "[Desktop Entry]\nType=Application\nName=Mail App\nExec=false\nMimeType=text/html;\n"
    );
    fixture.write("record.yaml", "message: hello\n");
    gsize pngSize = 0;
    const luciole::GString png(
        reinterpret_cast<char*>(g_base64_decode(
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+a4V0AAAAASUVORK5CYII=", &pngSize
        ))
    );
    fixture.write("image-without-extension", std::string(png.get(), pngSize));
    fs::create_symlink(".bash_history", fixture.path / "history-link");
    TEST_CHECK(::mkfifo((fixture.path / "pipe").c_str(), 0600) == 0);
    DirectorySession session;
    session.open(fixture.location());
    ready(pump, session);
    TEST_CHECK(entry(session, ".bash_history").contentType == "text/plain");
    TEST_CHECK(entry(session, "extensionless").contentType == "text/plain");
    TEST_CHECK(entry(session, "binary").contentType == "application/octet-stream");
    TEST_CHECK(entry(session, "launcher.desktop").contentType == "application/x-desktop");
    TEST_CHECK(entry(session, "record.yaml").contentType == "application/yaml");
    const luciole::GString launcherDescription(g_content_type_get_description("application/x-desktop"));
    const auto launcherDetails =
        luciole::readFileDetails(Location::fromPath((fixture.path / "launcher.desktop").native()), {});
    TEST_CHECK(launcherDetails.typeDescription == launcherDescription.get());
    TEST_CHECK(launcherDetails.displayName == "launcher.desktop");
    TEST_CHECK(
        luciole::readFileDetails(Location::fromPath((fixture.path / "binary").native()), {}).typeDescription == "File"
    );
    TEST_CHECK(
        luciole::readFileDetails(Location::fromPath((fixture.path / "history-link").native()), {}).typeDescription
        == "Link"
    );
    TEST_CHECK(entry(session, "image-without-extension").contentType == "image/png");
    TEST_CHECK(entry(session, "history-link").symlink && entry(session, "history-link").contentType == "inode/symlink");
    TEST_CHECK(entry(session, "pipe").type == luciole::FileType::Special);
    const auto details = luciole::readFileDetails(Location::fromPath((fixture.path / ".bash_history").native()), {});
    const luciole::GString textDescription(g_content_type_get_description("text/plain"));
    TEST_CHECK(details.typeDescription == textDescription.get());
    TEST_CHECK(
        luciole::readFileDetails(Location::fromPath((fixture.path / "history-link").native()), {}).type
        == luciole::FileType::Symlink
    );
    TEST_CHECK(
        luciole::readFileDetails(Location::fromPath((fixture.path / "pipe").native()), {}).type
        == luciole::FileType::Special
    );
    luciole::RecursiveSearch search;
    search.start(fixture.location(), "bash_history", true);
    pump.until([&] { return search.snapshot().status != DirectoryStatus::Loading; });
    TEST_CHECK(
        search.snapshot().status == DirectoryStatus::Ready
        && search.snapshot().entries.size() == 1
        && search.snapshot().entries.front().contentType == "text/plain"
    );
    fixture.write("extensionless", std::string("\0\1\2\3\0\xff", 6));
    pump.until([&] {
      return session.snapshot().status == DirectoryStatus::Ready
          && entry(session, "extensionless").contentType == "application/octet-stream";
    });

    const luciole::GioPtr<GFileInfo> info(g_file_info_new());
    TEST_CHECK(!luciole::readContentType(info.get()));
    g_file_info_set_attribute_string(info.get(), G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE, "text/plain");
    TEST_CHECK(luciole::readContentType(info.get()) == "text/plain");
    g_file_info_set_content_type(info.get(), "application/octet-stream");
    TEST_CHECK(luciole::readContentType(info.get()) == "application/octet-stream");
    g_file_info_set_content_type(info.get(), "");
    TEST_CHECK(luciole::readContentType(info.get()) == "text/plain");
    g_file_info_set_content_type(info.get(), "\xff");
    TEST_CHECK(luciole::readContentType(info.get()) == "text/plain");
    g_file_info_set_attribute_uint32(info.get(), G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE, 42);
    TEST_CHECK(luciole::readContentType(info.get()) == "text/plain");
  }

  void testEnumerationAndMonitoring(Pump& pump) {
    Fixture fixture;
    const std::string unusual = "raw#%\n" + std::string(1, static_cast<char>(0xFF));
    fixture.write(unusual);
    fixture.write(".hidden");
    fs::create_directory(fixture.path / "folder");
    fs::create_symlink("missing-target", fixture.path / "broken-link");
    // Cross several asynchronous batches without turning hard links into one entry.
    for (int i = 0; i < 150; ++i) {
      fixture.write(std::to_string(i));
    }
    fs::create_hard_link(fixture.path / "0", fixture.path / "hard-link");
    DirectorySession session;
    session.open(fixture.location());
    TEST_CHECK(session.snapshot().status == DirectoryStatus::Loading);
    ready(pump, session);
    TEST_CHECK(session.snapshot().entries.size() == 155);
    TEST_CHECK(!session.snapshot().monitorError);
    TEST_CHECK(entry(session, unusual).location().nativePath() == (fixture.path / unusual).native());
    TEST_CHECK(g_utf8_validate(entry(session, unusual).displayName().c_str(), -1, nullptr));
    TEST_CHECK(entry(session, ".hidden").hidden);
    TEST_CHECK(entry(session, "broken-link").symlink);
    TEST_CHECK(entry(session, "folder").type == luciole::FileType::Directory);
    TEST_CHECK(entry(session, "0").id != entry(session, "hard-link").id);
    const auto id = entry(session, unusual).id;
    TEST_CHECK(entry(session, "folder").contentType == "inode/directory");
    session.refresh();
    ready(pump, session);
    TEST_CHECK(entry(session, unusual).id == id);
    fs::rename(fixture.path / unusual, fixture.path / "renamed");
    pump.until([&session] {
      return session.snapshot().status == DirectoryStatus::Ready && hasEntry(session, "renamed");
    });
    TEST_CHECK(entry(session, "renamed").id == id);
    fixture.write("renamed", "longer contents");
    pump.until([&session] { return entry(session, "renamed").size == 15; });
    TEST_CHECK(entry(session, "renamed").id == id);
    fs::remove(fixture.path / "renamed");
    pump.until([&session] { return !hasEntry(session, "renamed"); });
    fixture.write("renamed");
    pump.until([&session] { return hasEntry(session, "renamed"); });
    TEST_CHECK(entry(session, "renamed").id != id);
  }

  void testSearchSnapshotOwnership(Pump& pump) {
    Fixture fixture;
    for (int i = 0; i < 150; ++i) {
      fixture.write("match-" + std::to_string(i));
    }
    const std::string raw = "match-raw-%\n\xff";
    fixture.write(raw);
    luciole::RecursiveSearch search;
    std::vector<luciole::DirectorySnapshot> published;
    search.setChangedCallback([&] {
      if (!search.snapshot().entries.empty()) {
        published.push_back(search.snapshot());
      }
    });
    search.start(fixture.location(), "match", true);
    pump.until([&] { return search.snapshot().status != DirectoryStatus::Loading; });
    TEST_CHECK(search.snapshot().status == DirectoryStatus::Ready && search.snapshot().entries.size() == 151);
    TEST_CHECK(published.size() > 1 && published.front().entries.size() < 151);
    const auto retained = published.front();
    const auto* first = &retained.entries.front();
    const auto found = std::ranges::find(search.snapshot().entries, first->id, &luciole::DirectoryEntry::id);
    TEST_CHECK(found != search.snapshot().entries.end() && &*found == first);
    const auto unusual = std::ranges::find(search.snapshot().entries, raw, &luciole::DirectoryEntry::name);
    TEST_CHECK(
        unusual != search.snapshot().entries.end() && unusual->location().nativePath() == (fixture.path / raw).native()
    );
    const auto complete = search.snapshot();
    search.setChangedCallback({});
    search.start(fixture.location(), "no matches", true);
    search.cancel();
    TEST_CHECK(retained.entries.size() < 151 && &retained.entries.front() == first);
    TEST_CHECK(complete.entries.size() == 151 && complete.entries.front().id == first->id);
    TEST_CHECK(first->location().nativePath().has_value());
  }

  void testGenerationAndLifetime(Pump& pump) {
    Fixture first;
    Fixture second;
    first.write("first");
    second.write("second");
    DirectorySession session;
    session.open(first.location());
    const auto generation = session.snapshot().generation;
    session.open(second.location());
    ready(pump, session);
    TEST_CHECK(session.snapshot().generation > generation);
    TEST_CHECK(!hasEntry(session, "first") && hasEntry(session, "second"));
    const auto retained = session.snapshot();
    session.open(first.location());
    session.cancel();
    bool drained = false;
    g_idle_add(
        +[](gpointer data) -> gboolean {
          *static_cast<bool*>(data) = true;
          return G_SOURCE_REMOVE;
        },
        &drained
    );
    pump.until([&drained] { return drained; });
    TEST_CHECK(session.snapshot().status == DirectoryStatus::Cancelled);
    TEST_CHECK(retained.status == DirectoryStatus::Ready && retained.entries.front().name == "second");
    session.refresh();
    ready(pump, session);
    first.write("after-resume");
    pump.until([&session] { return hasEntry(session, "after-resume"); });
    const auto beforeCancel = entry(session, "first").id;
    session.cancel();
    fs::remove(first.path / "first");
    first.write("first");
    session.refresh();
    ready(pump, session);
    TEST_CHECK(entry(session, "first").id != beforeCancel);

    auto dying = std::make_unique<DirectorySession>();
    dying->setChangedCallback([&dying] { dying.reset(); });
    dying->open(first.location());
    // A worker wakeup must reach the GLib fd through our poll adapter.
    bool woke = false;
    std::thread worker([&woke] {
      g_main_context_invoke(
          nullptr,
          +[](gpointer data) -> gboolean {
            *static_cast<bool*>(data) = true;
            return G_SOURCE_REMOVE;
          },
          &woke
      );
    });
    worker.join();
    pump.until([&woke] { return woke; });
  }

  void testChangesDuringLoading(Pump& pump) {
    Fixture fixture;
    fixture.write("original");
    fixture.write("unchanged");
    DirectorySession session;
    session.open(fixture.location());
    ready(pump, session);
    const auto unchangedId = entry(session, "unchanged").id;
    bool changed = false;
    session.setChangedCallback([&] {
      if (!changed && session.snapshot().status == DirectoryStatus::Loading) {
        changed = true;
        fs::rename(fixture.path / "original", fixture.path / "moved");
        fixture.write("during-load");
      }
    });
    session.refresh();
    pump.until([&session] {
      return session.snapshot().status == DirectoryStatus::Ready
          && hasEntry(session, "moved")
          && hasEntry(session, "during-load")
          && !hasEntry(session, "original");
    });
    // An explicit rescan can see the new name before the monitor reports its rename.
    // Monitor-driven rename continuity is covered by testEnumerationAndMonitoring.
    TEST_CHECK(entry(session, "unchanged").id == unchangedId);
    const auto movedId = entry(session, "moved").id;

    // An atomic replacement must invalidate the target's old identity, even
    // when the temporary source never appeared in a published listing.
    fixture.write("replacement-tmp", "replacement");
    fs::rename(fixture.path / "replacement-tmp", fixture.path / "moved");
    pump.until([&session, movedId] {
      return entry(session, "moved").id != movedId && entry(session, "moved").size == 11;
    });
    session.setChangedCallback({});
    fs::remove_all(fixture.path);
    pump.until([&session] { return session.snapshot().status == DirectoryStatus::Error; });
    TEST_CHECK(session.snapshot().error->kind == luciole::FileErrorKind::Missing);
    TEST_CHECK(session.snapshot().entries.empty());
  }

  void testSilentMonitorRescans(Pump& pump) {
    Fixture fixture;
    fixture.write("seed.txt", "one");

    DirectorySession session;
    session.open(fixture.location());
    ready(pump, session);
    pump.until([&session] { return !session.snapshot().metadataLoading; });
    const auto initialGen = session.snapshot().generation;

    bool sawLoading = false;
    bool sawMetadataLoading = false;
    int generationChanges = 0;
    auto lastGen = initialGen;
    session.setChangedCallback([&] {
      const auto& snap = session.snapshot();
      if (snap.status == DirectoryStatus::Loading) {
        sawLoading = true;
      }
      if (snap.metadataLoading) {
        sawMetadataLoading = true;
      }
      if (snap.generation != lastGen) {
        lastGen = snap.generation;
        ++generationChanges;
      }
    });

    // Adding a file on a monitored folder must update silently without flashing Loading or clearing metadata.
    fixture.write("added.txt", "hello");
    pump.until([&] { return hasEntry(session, "added.txt"); });
    TEST_CHECK(!sawLoading && !sawMetadataLoading);
    TEST_CHECK(generationChanges == 1);
    TEST_CHECK(session.snapshot().metadata.access.read == true);
    session.setChangedCallback({});

    // In-place edits on a monitored catalogue folder must still refresh cached facts without flashing Loading.
    Fixture catalogueFixture;
    catalogueFixture.write("seed.txt", "one");
    for (int i = 0; i < 520; ++i) {
      catalogueFixture.write(std::format("item-{:04}.txt", i), "x");
    }
    DirectorySession catalogue;
    catalogue.setCatalogueEnabled(true);
    catalogue.open(catalogueFixture.location());
    ready(pump, catalogue);
    pump.until([&catalogue] { return !catalogue.snapshot().metadataLoading; });
    TEST_CHECK(catalogue.snapshot().entries.isCatalogue());
    std::size_t seedIndex = 0;
    for (std::size_t i = 0; i < catalogue.snapshot().entries.size(); ++i) {
      if (catalogue.snapshot().entries.brief(i).name == "seed.txt") {
        seedIndex = i;
        break;
      }
    }
    // An unchanged silent scan must resume even the first metadata request before anything is cached.
    const auto id = catalogue.snapshot().entries.brief(seedIndex).id;
    catalogue.requestMetadata(seedIndex, id);
    catalogue.revalidate(true);
    pump.until([&] { return entry(catalogue, "seed.txt").size == 3; });

    bool catalogueSawLoading = false;
    catalogue.setChangedCallback([&] {
      if (catalogue.snapshot().status == DirectoryStatus::Loading) {
        catalogueSawLoading = true;
      }
    });
    catalogueFixture.write("seed.txt", "updated-content");
    pump.until([&] { return entry(catalogue, "seed.txt").size == 15; });
    TEST_CHECK(!catalogueSawLoading);
    catalogue.setChangedCallback({});

    for (const auto permissions : {fs::perms::owner_read, fs::perms::owner_all}) {
      fs::permissions(catalogueFixture.path / "seed.txt", permissions);
      pump.until([&] { return catalogue.snapshot().metadataLoading; });
      TEST_CHECK(!catalogue.snapshot().entries.known(seedIndex));
      pump.until([&] { return !catalogue.snapshot().metadataLoading; });
      catalogue.requestMetadata(seedIndex, id, luciole::EntryDetails::Permissions);
      pump.until([&] { return catalogue.snapshot().entries.known(seedIndex) != nullptr; });
      TEST_CHECK(
          catalogue.snapshot().entries.known(seedIndex)->details.mode == static_cast<std::uint32_t>(permissions)
      );
    }
  }

  void testLateAdditionNotifications(Pump& pump, bool catalogue) {
    Fixture fixture;
    Fixture incoming;
    int scans = 0;
    DirectorySession session;
    DirectorySession::ProbePolicy policy;
    // The native listing classifies the folder on each completed scan, including identical results.
    policy.networkCheck = [&](const std::string&) {
      ++scans;
      return false;
    };
    session.setProbePolicy(std::move(policy));
    session.setCatalogueEnabled(catalogue);
    session.open(fixture.location());
    ready(pump, session);

    struct Capture {
      luciole::GioPtr<GFile> folder;
      luciole::GioPtr<GFileMonitor> monitor;
    } capture{luciole::gioFile(fixture.location()), {}};
    struct Hook {
      guint signal;
      gulong id;
      ~Hook() { g_signal_remove_emission_hook(signal, id); }
    };
    const auto signal = g_signal_lookup("changed", G_TYPE_FILE_MONITOR);
    const Hook hook{
        signal,
        g_signal_add_emission_hook(
            signal, 0,
            +[](GSignalInvocationHint*, guint, const GValue* values, gpointer data) -> gboolean {
              auto& capture = *static_cast<Capture*>(data);
              auto* file = G_FILE(g_value_get_object(values + 1));
              if (!capture.monitor && file && g_file_has_parent(file, capture.folder.get())) {
                capture.monitor.reset(G_FILE_MONITOR(g_object_ref(g_value_get_object(values))));
              }
              return TRUE;
            },
            &capture, nullptr
        )
    };
    TEST_CHECK(hook.id != 0);
    fixture.write("capture-monitor");
    pump.until([&] { return capture.monitor != nullptr; });
    // Hold actual monitor delivery while a real rescan discovers the output first.
    const auto block = [&](bool blocked) {
      const auto count = blocked ? g_signal_handlers_block_matched(
                                       capture.monitor.get(), G_SIGNAL_MATCH_ID, signal, 0, nullptr, nullptr, nullptr
                                   )
                                 : g_signal_handlers_unblock_matched(
                                       capture.monitor.get(), G_SIGNAL_MATCH_ID, signal, 0, nullptr, nullptr, nullptr
                                   );
      TEST_CHECK(count != 0);
    };
    block(true);
    session.refresh();
    ready(pump, session);
    const auto notify = [&](std::string_view name, GFileMonitorEvent event, bool expectPublish,
                            const char* other = nullptr) {
      const auto file = luciole::gioFile(Location::fromPath((fixture.path / name).native()));
      const auto target =
          other ? luciole::gioFile(Location::fromPath((fixture.path / other).native())) : luciole::GioPtr<GFile>{};
      const auto generation = session.snapshot().generation;
      const auto before = scans;
      block(false);
      g_file_monitor_emit_event(capture.monitor.get(), file.get(), target.get(), event);
      block(true);
      session.setUpdatesDeferred(false);
      if (expectPublish) {
        pump.until([&] {
          return session.snapshot().generation > generation && session.snapshot().status == DirectoryStatus::Ready;
        });
      } else {
        pump.until([&] { return scans > before; });
        TEST_CHECK(session.snapshot().generation == generation && session.snapshot().status == DirectoryStatus::Ready);
      }
    };

    fs::create_directory(fixture.path / "created");
    session.refresh();
    ready(pump, session);
    const auto created = entry(session, "created").id;
    notify("created", G_FILE_MONITOR_EVENT_CREATED, false);
    TEST_CHECK(entry(session, "created").id == created);

    fs::create_directory(incoming.path / "moved");
    fs::rename(incoming.path / "moved", fixture.path / "moved");
    session.refresh();
    ready(pump, session);
    const auto moved = entry(session, "moved").id;
    notify("moved", G_FILE_MONITOR_EVENT_MOVED_IN, false);
    TEST_CHECK(entry(session, "moved").id == moved);
    fs::create_directory(incoming.path / "replacement");
    fs::rename(incoming.path / "replacement", fixture.path / "moved");
    notify("moved", G_FILE_MONITOR_EVENT_MOVED_IN, true);
    TEST_CHECK(entry(session, "moved").id != moved);

    // A file that came and went without changing the listing leaves no trace on a later addition of the same name.
    notify("transient", G_FILE_MONITOR_EVENT_DELETED, false);
    fs::create_directory(fixture.path / "transient");
    session.refresh();
    ready(pump, session);
    const auto transient = entry(session, "transient").id;
    notify("transient", G_FILE_MONITOR_EVENT_CREATED, false);
    TEST_CHECK(entry(session, "transient").id == transient);

    fixture.write("unannounced");
    session.refresh();
    ready(pump, session);
    const auto unannounced = entry(session, "unannounced").id;
    fixture.write("replacement", "new contents");
    fs::rename(fixture.path / "replacement", fixture.path / "unannounced");
    notify("replacement", G_FILE_MONITOR_EVENT_RENAMED, true, "unannounced");
    TEST_CHECK(entry(session, "unannounced").id != unannounced);
    TEST_CHECK(entry(session, "unannounced").size == 12);

    if (!catalogue) {
      // A deferred duplicate event can interrupt the first content-type read.
      fixture.write("picture", std::string("\x89PNG\r\n\x1a\n", 8) + std::string(64, '\0'));
      session.refresh();
      pump.until([&] { return session.snapshot().contentTypesPending; });
      session.setUpdatesDeferred(true);
      notify("picture", G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT, false);
      ready(pump, session);
      TEST_CHECK(entry(session, "picture").contentType == "image/png");
    }
  }

  void testErrorsAndEmpty(Pump& pump) {
    Fixture fixture;
    DirectorySession session;
    session.open(fixture.location());
    ready(pump, session);
    TEST_CHECK(session.snapshot().entries.empty());
    session.open(Location::fromPath((fixture.path / "missing").native()));
    pump.until([&session] { return session.snapshot().status == DirectoryStatus::Error; });
    TEST_CHECK(session.snapshot().error->kind == luciole::FileErrorKind::Missing);
    fixture.write("plain-file");
    session.open(Location::fromPath((fixture.path / "plain-file").native()));
    pump.until([&session] { return session.snapshot().status == DirectoryStatus::Error; });
    TEST_CHECK(session.snapshot().error->kind == luciole::FileErrorKind::NotDirectory);
    session.open(Location::fromUri("luciole-missing-provider://user:secret@example.invalid/folder"));
    pump.until([&session] { return session.snapshot().status == DirectoryStatus::Error; });
    TEST_CHECK(session.snapshot().error->kind == luciole::FileErrorKind::Unsupported);
    const auto& message = session.snapshot().error->message;
    TEST_CHECK(message.contains("luciole-missing-provider://") && message.contains("GIO/GVfs"));
    TEST_CHECK(!message.contains("user") && !message.contains("secret") && !message.contains("example.invalid"));
    session.open(fixture.location());
    ready(pump, session);
    TEST_CHECK(!session.snapshot().error && !session.snapshot().entries.empty());
  }

  // A folder that changes faster than it can be scanned still publishes, at a bounded rate.
  void testChurnDoesNotStarve(Pump& pump) {
    Fixture fixture;
    for (int index = 0; index < 20'000; ++index) {
      const std::ofstream file(fixture.path / std::format("file-{:05d}", index));
    }
    DirectorySession session;
    std::size_t published = 0;
    session.setChangedCallback([&] { published += session.snapshot().status == DirectoryStatus::Ready ? 1 : 0; });
    // Creations and deletions are not rate-limited by GIO, unlike content changes.
    const std::jthread writer([&fixture](const std::stop_token& stop) {
      for (int index = 0; !stop.stop_requested(); ++index) {
        const std::ofstream file(fixture.path / std::format("busy-{}", index));
        std::error_code ignored;
        fs::remove(fixture.path / std::format("busy-{}", index - 1), ignored);
        std::this_thread::sleep_for(5ms);
      }
    });
    const auto start = std::chrono::steady_clock::now();
    session.open(fixture.location());
    pump.until([&published] { return published > 0; });
    TEST_CHECK(std::chrono::steady_clock::now() - start < 3s);
    while (std::chrono::steady_clock::now() - start < 4s) {
      pump.once();
    }
    TEST_CHECK(published >= 2);
    session.setChangedCallback({});
  }

  bool unknown(const luciole::FileAccess& access) {
    const auto values = {access.read, access.write, access.execute, access.rename, access.trash, access.remove};
    return std::ranges::all_of(values, [](const auto value) { return !value.has_value(); });
  }

  void testMetadataAbsenceAndTypes() {
    const luciole::GioPtr<GFileInfo> info(g_file_info_new());
    TEST_CHECK(!luciole::readContentType(info.get()));
    g_file_info_set_attribute_boolean(info.get(), G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE, true);
    TEST_CHECK(!luciole::readContentType(info.get()));
    g_file_info_set_attribute_string(info.get(), G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE, "");
    TEST_CHECK(!luciole::readContentType(info.get()));
    g_file_info_set_attribute_string(info.get(), G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE, "\xff");
    TEST_CHECK(!luciole::readContentType(info.get()));
    g_file_info_set_attribute_string(info.get(), G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE, "text/plain");
    TEST_CHECK(luciole::readContentType(info.get()) == "text/plain");
    TEST_CHECK(
        unknown(luciole::readFileAccess(info.get()))
        && !luciole::readFilesystemInfo(info.get()).readOnly.has_value()
        && !luciole::readFilesystemInfo(info.get()).freeBytes.has_value()
    );
    g_file_info_set_attribute_boolean(info.get(), G_FILE_ATTRIBUTE_ACCESS_CAN_READ, true);
    g_file_info_set_attribute_boolean(info.get(), G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE, false);
    g_file_info_set_attribute_string(info.get(), G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE, "false");
    g_file_info_set_attribute_boolean(info.get(), G_FILE_ATTRIBUTE_FILESYSTEM_READONLY, false);
    g_file_info_set_attribute_uint32(info.get(), G_FILE_ATTRIBUTE_FILESYSTEM_TYPE, 1);
    g_file_info_set_attribute_string(info.get(), G_FILE_ATTRIBUTE_FILESYSTEM_FREE, "1024");
    const auto access = luciole::readFileAccess(info.get());
    const auto filesystem = luciole::readFilesystemInfo(info.get());
    TEST_CHECK(access.read == true && access.remove == false && !access.write.has_value());
    TEST_CHECK(
        filesystem.readOnly == false
        && !filesystem.remote.has_value()
        && !filesystem.type.has_value()
        && !filesystem.freeBytes.has_value()
    );
    g_file_info_set_attribute_uint64(info.get(), G_FILE_ATTRIBUTE_FILESYSTEM_FREE, 0);
    TEST_CHECK(luciole::readFilesystemInfo(info.get()).freeBytes == 0);
    g_file_info_set_attribute_uint64(info.get(), G_FILE_ATTRIBUTE_FILESYSTEM_FREE, G_MAXUINT64);
    TEST_CHECK(luciole::readFilesystemInfo(info.get()).freeBytes == G_MAXUINT64);
  }

  void testCapabilityLifecycle(Pump& pump) {
    Fixture fixture;
    fixture.write("plain");
    const auto file = fixture.path / "plain";
    fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write);
    DirectorySession session;
    session.open(fixture.location());
    TEST_CHECK(session.snapshot().metadataLoading && unknown(session.snapshot().metadata.access));
    ready(pump, session);
    pump.until([&session] { return !session.snapshot().metadataLoading; });
    TEST_CHECK(!session.snapshot().accessError && !session.snapshot().filesystemError);
    TEST_CHECK(
        session.snapshot().metadata.access.read == true
        && session.snapshot().metadata.access.write == true
        && session.snapshot().metadata.access.execute == true
    );
    TEST_CHECK(session.snapshot().metadata.filesystem.readOnly == false);
    TEST_CHECK(session.snapshot().metadata.filesystem.freeBytes.has_value());
    // Local listings defer read/write/execute to entryAccess(), which asks the filesystem.
    TEST_CHECK(entry(session, "plain").accessDeferred && !entry(session, "plain").access.read.has_value());
    TEST_CHECK(
        luciole::entryAccess(entry(session, "plain")).read == true
        && luciole::entryAccess(entry(session, "plain")).write == true
        && luciole::entryAccess(entry(session, "plain")).execute == false
    );
    const auto id = entry(session, "plain").id;
    const auto published = session.snapshot();
    const auto* retainedEntry = &published.entries.front();
    TEST_CHECK(retainedEntry == &session.snapshot().entries.front());
    const auto generation = session.snapshot().generation;
    bool invalidated = false;
    session.setChangedCallback([&] {
      if (session.snapshot().generation == generation
          && session.snapshot().metadataLoading
          && !session.snapshot().metadata.filesystem.freeBytes.has_value()
          && unknown(session.snapshot().metadata.access)
          && unknown(entry(session, "plain").access)) {
        TEST_CHECK(session.snapshot().metadata.filesystem.readOnly == false);
        invalidated = true;
      }
    });
    fs::permissions(file, fs::perms::owner_all);
    pump.until([&] {
      return session.snapshot().generation > generation
          && session.snapshot().status == DirectoryStatus::Ready
          && !session.snapshot().metadataLoading;
    });
    TEST_CHECK(invalidated && entry(session, "plain").id == id);
    TEST_CHECK(published.status == DirectoryStatus::Ready && retainedEntry->access.rename == true);
    TEST_CHECK(&published.entries.front() == retainedEntry && retainedEntry->access.remove == true);
    TEST_CHECK(luciole::entryAccess(entry(session, "plain")).execute == (::access(file.c_str(), X_OK) == 0));
    session.setChangedCallback({});
    fs::permissions(file, fs::perms::owner_read);
    session.refresh();
    TEST_CHECK(
        session.snapshot().metadataLoading
        && !session.snapshot().metadata.filesystem.freeBytes.has_value()
        && unknown(session.snapshot().metadata.access)
        && unknown(entry(session, "plain").access)
    );
    ready(pump, session);
    pump.until([&session] { return !session.snapshot().metadataLoading; });
    TEST_CHECK(luciole::entryAccess(entry(session, "plain")).write == (::access(file.c_str(), W_OK) == 0));
    session.cancel();
    TEST_CHECK(
        !session.snapshot().metadataLoading
        && !session.snapshot().metadata.filesystem.freeBytes.has_value()
        && unknown(session.snapshot().metadata.access)
        && unknown(entry(session, "plain").access)
    );

    session.open(Location::fromPath(file.native()));
    pump.until([&session] { return session.snapshot().status == DirectoryStatus::Error; });
    TEST_CHECK(
        !session.snapshot().metadataLoading
        && unknown(session.snapshot().metadata.access)
        && !session.snapshot().metadata.filesystem.readOnly.has_value()
    );
    // Retire a file query immediately: its non-executable access must never
    // replace the next directory generation's traversal capability.
    session.open(Location::fromPath(file.native()));
    session.open(fixture.location());
    ready(pump, session);
    pump.until([&session] { return !session.snapshot().metadataLoading; });
    TEST_CHECK(session.snapshot().metadata.access.execute == true);
  }

  // Every fact of a native listing equals what GIO's local backend reports for the same file.
  void compareWithGio(const luciole::DirectoryEntry& entry) {
    const auto location = entry.location();
    const auto file = luciole::gioFile(location);
    const luciole::GioPtr<GFileInfo> info(g_file_query_info(
        file.get(), "standard::*,time::*,unix::*,owner::*,access::*,etag::value,id::*",
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, nullptr, nullptr
    ));
    TEST_CHECK(info);
    TEST_CHECK(entry.accessDeferred);
    TEST_CHECK(entry.name == g_file_info_get_name(info.get()));
    TEST_CHECK(entry.displayName() == g_file_info_get_display_name(info.get()));
    TEST_CHECK(entry.type == luciole::fileType(g_file_info_get_file_type(info.get())));
    TEST_CHECK(entry.symlink == luciole::readIsSymlink(info.get()));
    TEST_CHECK(entry.hidden == (g_file_info_get_is_hidden(info.get()) != FALSE || entry.name.starts_with('.')));
    TEST_CHECK(entry.size == luciole::infoUint64(info.get(), G_FILE_ATTRIBUTE_STANDARD_SIZE));
    TEST_CHECK(entry.modifiedSeconds == luciole::infoUint64(info.get(), G_FILE_ATTRIBUTE_TIME_MODIFIED));
    TEST_CHECK(entry.etag() == std::optional<std::string>(g_file_info_get_etag(info.get())));
    const auto changed = luciole::infoUint64(info.get(), G_FILE_ATTRIBUTE_TIME_CHANGED);
    const auto nanos = luciole::infoUint32(info.get(), "time::changed-nsec");
    TEST_CHECK(changed && nanos && entry.contentRevision == luciole::ChangeRevision(*changed, *nanos));
    TEST_CHECK(entry.details == luciole::readEntryMetadata(info.get()));
    TEST_CHECK(entry.identity() == luciole::readFileIdentity(info.get()));
    TEST_CHECK(entry.contentType == luciole::readContentType(info.get()));
    // A link shows its target's icon instead, from the icon pass; see testCustomIcons().
    TEST_CHECK(entry.symlink || (entry.icon && *entry.icon == luciole::readFileIcon(info.get(), location)));
    const auto expected = luciole::readFileAccess(info.get());
    TEST_CHECK(entry.access.rename == expected.rename);
    TEST_CHECK(entry.access.remove == expected.remove);
    TEST_CHECK(entry.access.trash == expected.trash);
    const auto deferred = luciole::entryAccess(entry);
    TEST_CHECK(deferred.read == expected.read && deferred.write == expected.write);
    TEST_CHECK(deferred.execute == expected.execute);
  }

  void testNativeMatchesGio(Pump& pump) {
    Fixture fixture;
    const auto write = [&](const std::string& name, const std::string& contents, fs::perms mode) {
      std::ofstream(fixture.path / name, std::ios::binary) << contents;
      fs::permissions(fixture.path / name, mode);
    };
    write("regular.txt", "text", fs::perms::owner_read | fs::perms::owner_write);
    write("empty", "", fs::perms::owner_read | fs::perms::owner_write);
    write("readonly", "fixed", fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read);
    write("script.sh", "#!/bin/sh\ntrue\n", fs::perms::owner_all);
    write("picture", std::string("\x89PNG\r\n\x1a\n", 8) + std::string(64, '\0'), fs::perms::owner_read);
    write("raw-\xff", "raw", fs::perms::owner_read | fs::perms::owner_write);
    write("ünï côdé.txt", "unicode", fs::perms::owner_read | fs::perms::owner_write);
    write(".hidden", "regular.txt\npicture\n", fs::perms::owner_read | fs::perms::owner_write);
    fs::create_symlink("regular.txt", fixture.path / "link");
    fs::create_symlink("missing", fixture.path / "broken");
    fs::create_directory_symlink("locked", fixture.path / "folder-link");
    TEST_CHECK(::mkfifo((fixture.path / "fifo").c_str(), 0600) == 0);
    fs::create_directory(fixture.path / "locked");
    std::ofstream(fixture.path / "locked" / "inner") << "inner";
    fs::permissions(fixture.path / "locked", fs::perms::owner_read | fs::perms::owner_exec);

    DirectorySession session;
    for (const auto& folder : {fixture.path, fixture.path / "locked"}) {
      session.open(Location::fromPath(folder.native()));
      ready(pump, session);
      TEST_CHECK(!session.snapshot().entries.empty());
      for (const auto& entry : session.snapshot().entries) {
        compareWithGio(entry);
      }
      if (folder == fixture.path) {
        pump.until([&] { return linksToDirectory(session, "folder-link"); });
        TEST_CHECK(!entry(session, "link").linksToDirectory && !entry(session, "broken").linksToDirectory);
        TEST_CHECK(!entry(session, "locked").linksToDirectory);
        // A link to a folder shows the plain folder icon, a link to a file its target's icon; a broken link keeps
        // the link icon.
        pump.until([&] { return *entry(session, "link").icon == *entry(session, "regular.txt").icon; });
        TEST_CHECK(*entry(session, "folder-link").icon == *entry(session, "locked").icon);
        TEST_CHECK(*entry(session, "broken").icon == gioIcon(entry(session, "broken").location()));
      }
    }
    // Root can retain write access after chmod, including in the CI container.
    TEST_CHECK(entry(session, "inner").access.rename == (::access((fixture.path / "locked").c_str(), W_OK) == 0));
    fs::permissions(fixture.path / "locked", fs::perms::owner_all);
  }

  // Uncertain names publish at once with their name-based type; GIO's sniffed type follows, and rescans of an
  // unchanged file keep it without reading the file again.
  void testDeferredSniffing(Pump& pump) {
    Fixture fixture;
    const auto picture = fixture.path / "picture";
    std::ofstream(picture, std::ios::binary) << std::string("\x89PNG\r\n\x1a\n", 8) << std::string(64, '\0');
    DirectorySession session;
    bool publishedPending = false;
    session.setChangedCallback([&] {
      publishedPending = publishedPending
          || (session.snapshot().status == DirectoryStatus::Ready && session.snapshot().contentTypesPending);
    });
    session.open(Location::fromPath(fixture.path.native()));
    ready(pump, session);
    TEST_CHECK(publishedPending);
    TEST_CHECK(entry(session, "picture").contentType == "image/png");

    publishedPending = false;
    session.refresh();
    ready(pump, session);
    TEST_CHECK(!publishedPending && entry(session, "picture").contentType == "image/png");

    std::ofstream(picture, std::ios::binary | std::ios::trunc) << "plain words\n";
    session.refresh();
    ready(pump, session);
    TEST_CHECK(publishedPending && entry(session, "picture").contentType == "text/plain");
    session.setChangedCallback({});
  }

  void testBrowseCatalogue(Pump& pump) {
    Fixture fixture;
    for (int i = 0; i < 1400; ++i) {
      fixture.write(std::format("file{}.txt", i), "");
    }
    const std::string raw = "raw-" + std::string(1, static_cast<char>(0xFF));
    fixture.write(raw, "raw bytes");
    fixture.write("Straße.txt", "Unicode");
    fixture.write("picture", std::string("\x89PNG\r\n\x1a\n", 8) + std::string(64, '\0'));
    fixture.write(".hidden", "file10.txt\n");
    const std::vector<std::string> iconFiles{"movie.mp4",        "second.mp4", "film.mkv",     "uppercase.MP4",
                                             "Straße-動画.webm", "photo.png",  "document.pdf", "bundle.tar.gz",
                                             "launcher.desktop", raw + ".MKV"};
    for (const auto& name : iconFiles) {
      fixture.write(name);
    }
    fs::create_symlink("movie.mp4", fixture.path / "link.mp4");
    TEST_CHECK(::mkfifo((fixture.path / "pipe.mp4").c_str(), 0600) == 0);
    fs::create_directory(fixture.path / "folder");
    fs::create_symlink("missing", fixture.path / "broken");
    fs::create_directory_symlink("folder", fixture.path / "folder-link");
    DirectorySession session;
    session.setCatalogueEnabled(true);
    session.open(fixture.location());
    ready(pump, session);
    pump.until([&] { return linksToDirectory(session, "folder-link"); });
    const auto initial = session.snapshot().entries;
    TEST_CHECK(initial.isCatalogue() && initial.size() == 1407 + iconFiles.size() + 2);
    const auto find = [&](const std::string& name) {
      for (std::size_t i = 0; i < initial.size(); ++i) {
        if (initial.brief(i).name == name) {
          return i;
        }
      }
      throw std::runtime_error("missing catalogue item");
    };
    const auto rawIndex = find(raw);
    const auto hiddenIndex = find("file10.txt");
    const auto pictureIndex = find("picture");
    const auto brokenIndex = find("broken");
    const auto folderLinkIndex = find("folder-link");
    TEST_CHECK(initial.brief(rawIndex).displayName != raw);
    TEST_CHECK(initial.brief(hiddenIndex).hidden && initial.brief(brokenIndex).symlink);
    TEST_CHECK(initial.brief(folderLinkIndex).linksToDirectory && !initial.brief(brokenIndex).linksToDirectory);
    TEST_CHECK(!initial.brief(find("folder")).linksToDirectory);
    TEST_CHECK(initial.location(rawIndex).nativePath() == (fixture.path / raw).native());
    for (std::size_t i = 0; i < initial.size(); ++i) {
      TEST_CHECK(!initial.known(i));
    }
    for (const auto& name : iconFiles) {
      const auto& placeholder = initial[find(name)];
      const auto expected = gioIcon(fixture.location().child(name));
      TEST_CHECK(placeholder.icon && placeholder.icon->names == expected.names);
      TEST_CHECK(placeholder.icon->filePath.empty() && placeholder.icon->desktopFile.empty());
      TEST_CHECK(placeholder.metadataPending && placeholder.queriedDetails == 0);
      TEST_CHECK(!placeholder.contentType && !placeholder.size && !placeholder.identity() && !placeholder.access.read);
    }
    TEST_CHECK(initial[find("movie.mp4")].icon == initial[find("second.mp4")].icon);
    TEST_CHECK(initial[find("link.mp4")].icon == luciole::localLinkIcon());
    TEST_CHECK(initial[find("pipe.mp4")].icon == luciole::localFileIcon());
    const auto& pending = initial[pictureIndex];
    TEST_CHECK(pending.metadataPending && !pending.size && !pending.identity());
    TEST_CHECK(pending.icon && pending.icon->names == luciole::localFileIcon()->names);
    const auto pendingIcon = pending.icon;
    // Requests made while a monitor rescan runs are dropped; like the view, ask again on every pass.
    pump.until([&] {
      for (const auto index : {rawIndex, hiddenIndex, pictureIndex, brokenIndex, folderLinkIndex}) {
        session.requestMetadata(index, initial.brief(index).id, luciole::EntryDetails::All);
      }
      const auto& entries = session.snapshot().entries;
      return entries.known(pictureIndex) != nullptr && entries.known(folderLinkIndex) != nullptr;
    });
    const auto rich = session.snapshot().entries;
    // GIO details never report a link's target, so they keep the catalogue's.
    TEST_CHECK(rich.known(folderLinkIndex)->linksToDirectory);
    TEST_CHECK(*rich.known(folderLinkIndex)->icon == gioIcon(fixture.location().child("folder")));
    TEST_CHECK(rich.sameCatalogue(initial) && pending.metadataPending && !initial.known(pictureIndex));
    const auto& picture = *rich.known(pictureIndex);
    TEST_CHECK(!picture.metadataPending && !picture.metadataFailed && picture.contentType == "image/png");
    TEST_CHECK(picture.identity() && picture.contentRevision && picture.size == 72);
    TEST_CHECK(
        rich.known(hiddenIndex)->hidden && rich.known(rawIndex)->displayName() == initial.brief(rawIndex).displayName
    );
    const auto icon = picture.icon;
    TEST_CHECK(icon != nullptr);
    TEST_CHECK(icon->names != pendingIcon->names && pending.icon == pendingIcon);
    TEST_CHECK(rich.withoutFacts()[find("movie.mp4")].icon == initial[find("movie.mp4")].icon);
    const auto pendingProjection = luciole::DirectoryEntries::project({initial}, {{0, find("movie.mp4")}});
    TEST_CHECK(pendingProjection.front().icon == initial[find("movie.mp4")].icon);
    // Real GIO is authoritative for visible facts, including content sniffing and true identities.
    const auto file = luciole::gioFile(picture.location());
    const luciole::GioPtr<GFileInfo> info(
        g_file_query_info(file.get(), "*", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, nullptr, nullptr)
    );
    TEST_CHECK(info && picture.identity() == luciole::readFileIdentity(info.get()));
    const auto access = luciole::readFileAccess(info.get());
    TEST_CHECK(
        picture.access.read == access.read
        && picture.access.write == access.write
        && picture.access.execute == access.execute
        && picture.access.rename == access.rename
        && picture.access.trash == access.trash
        && picture.access.remove == access.remove
    );
    TEST_CHECK(picture.details == luciole::readEntryMetadata(info.get()));
    // Walking beyond the working-set limit evicts facts, not catalogue names or retained snapshots.
    for (std::size_t begin = 0; begin < initial.size(); begin += 128) {
      const auto end = std::min(begin + 128, initial.size());
      pump.until([&] {
        bool known = true;
        for (auto i = begin; i < end; ++i) {
          if (!session.snapshot().entries.known(i)) {
            session.requestMetadata(i, initial.brief(i).id);
            known = false;
          }
        }
        return known;
      });
    }
    std::size_t retained = 0;
    for (std::size_t i = 0; i < initial.size(); ++i) {
      retained += session.snapshot().entries.known(i) != nullptr;
    }
    TEST_CHECK(retained == 1024 && rich.known(pictureIndex)->icon == icon);
    const auto projected = luciole::DirectoryEntries::project({rich}, {{0, pictureIndex}, {0, rawIndex}});
    TEST_CHECK(projected.front().identity() == picture.identity() && projected.back().name == raw);
    const auto columnIndex = initial.size() - 1;
    const auto beforeColumns = session.snapshot().entries;
    TEST_CHECK(beforeColumns.known(columnIndex) && beforeColumns.known(columnIndex)->queriedDetails == 0);
    TEST_CHECK(!beforeColumns.known(columnIndex)->details.owner && !beforeColumns.known(columnIndex)->details.mode);
    // A rescan can retire queued facts. Start one explicitly and keep requesting
    // the visible column until the new listing can serve it, just as the view does.
    session.refresh();
    TEST_CHECK(session.snapshot().status == DirectoryStatus::Loading);
    pump.until([&] {
      session.requestMetadata(columnIndex, initial.brief(columnIndex).id, luciole::EntryDetails::Permissions);
      const auto* value = session.snapshot().entries.known(columnIndex);
      return value && (value->queriedDetails & luciole::EntryDetails::Permissions) != 0;
    });
    const auto* permissions = session.snapshot().entries.known(columnIndex);
    TEST_CHECK(permissions->details.mode && !permissions->details.owner && !permissions->details.group);
    TEST_CHECK(!beforeColumns.known(columnIndex)->details.mode);
    session.refresh();
    pump.until([&] {
      session.requestMetadata(columnIndex, initial.brief(columnIndex).id, luciole::EntryDetails::All);
      const auto* value = session.snapshot().entries.known(columnIndex);
      return value && value->queriedDetails == luciole::EntryDetails::All;
    });
    TEST_CHECK(session.snapshot().entries.known(columnIndex)->details.owner);
    session.refresh();
    ready(pump, session);
    TEST_CHECK(session.snapshot().entries.brief(pictureIndex).id == initial.brief(pictureIndex).id);
    TEST_CHECK(!session.snapshot().entries.known(pictureIndex) && rich.known(pictureIndex)->size == 72);
    // Metadata-only refresh updates BrowseCatalogue facts even when the entry names did not change.
    pump.until([&] {
      session.requestMetadata(pictureIndex, initial.brief(pictureIndex).id, luciole::EntryDetails::Permissions);
      const auto* value = session.snapshot().entries.known(pictureIndex);
      return value && (value->queriedDetails & luciole::EntryDetails::Permissions) != 0;
    });
    const auto oldMode = session.snapshot().entries.known(pictureIndex)->details.mode;
    TEST_CHECK(oldMode.has_value());
    TEST_CHECK(::chmod((fixture.path / "picture").c_str(), (*oldMode & 07777U) == 0640U ? 0600U : 0640U) == 0);
    const std::uint32_t expectedMode = (*oldMode & 07777U) == 0640U ? 0600U : 0640U;
    session.revalidate(true);
    pump.until([&] {
      session.requestMetadata(pictureIndex, initial.brief(pictureIndex).id, luciole::EntryDetails::Permissions);
      const auto* value = session.snapshot().entries.known(pictureIndex);
      return value && value->details.mode && (*value->details.mode & 07777U) == expectedMode;
    });
    // Metadata-only refresh on an unmonitored BrowseCatalogue updates cached row facts without losing factsOrder.
    {
      Fixture remoteCatalogue;
      remoteCatalogue.write("target", "123");
      remoteCatalogue.write("neighbor", "abcd");
      for (int i = 0; i < 525; ++i) {
        remoteCatalogue.write(std::format("item-{:04d}", i));
      }
      DirectorySession unmonitored;
      unmonitored.setCatalogueEnabled(true);
      unmonitored.setProbePolicy({
          .networkCheck = [](const std::string&) { return true; },
          .minInterval = 30ms,
          .maxInterval = 60ms,
          .skipLocalMonitor = true,
          .onProbe = {},
      });
      unmonitored.open(remoteCatalogue.location());
      ready(pump, unmonitored);
      TEST_CHECK(!unmonitored.monitored() && unmonitored.snapshot().entries.isCatalogue());
      std::size_t targetIdx = 0;
      std::size_t neighborIdx = 0;
      for (std::size_t i = 0; i < unmonitored.snapshot().entries.size(); ++i) {
        const auto name = unmonitored.snapshot().entries.brief(i).name;
        if (name == "target") {
          targetIdx = i;
        } else if (name == "neighbor") {
          neighborIdx = i;
        }
      }
      const auto targetId = unmonitored.snapshot().entries.brief(targetIdx).id;
      const auto neighborId = unmonitored.snapshot().entries.brief(neighborIdx).id;
      pump.until([&] {
        unmonitored.requestMetadata(targetIdx, targetId, luciole::EntryDetails::Permissions);
        unmonitored.requestMetadata(neighborIdx, neighborId, 0);
        const auto* targetKnown = unmonitored.snapshot().entries.known(targetIdx);
        const auto* neighborKnown = unmonitored.snapshot().entries.known(neighborIdx);
        return targetKnown
            && (targetKnown->queriedDetails & luciole::EntryDetails::Permissions) != 0
            && neighborKnown != nullptr;
      });
      const auto beforeMode = unmonitored.snapshot().entries.known(targetIdx)->details.mode;
      TEST_CHECK(beforeMode.has_value() && unmonitored.snapshot().entries.known(targetIdx)->size == 3);
      const std::uint32_t nextMode = (*beforeMode & 07777U) == 0640U ? 0600U : 0640U;
      remoteCatalogue.write("target", "1234567");
      TEST_CHECK(::chmod((remoteCatalogue.path / "target").c_str(), nextMode) == 0);
      // Silent metadata-only revalidation must refresh already-cached facts automatically (no new requestMetadata).
      unmonitored.revalidate(true);
      pump.until([&] {
        const auto* value = unmonitored.snapshot().entries.known(targetIdx);
        return value && value->size == 7 && value->details.mode && (*value->details.mode & 07777U) == nextMode;
      });
      TEST_CHECK(unmonitored.snapshot().entries.known(neighborIdx) != nullptr);
    }
    // A retired ID cannot populate a new snapshot, and cancellation suppresses queued work.
    session.requestMetadata(pictureIndex, UINT64_MAX);
    session.requestMetadata(pictureIndex, session.snapshot().entries.brief(pictureIndex).id);
    session.cancel();
    pump.once();
    TEST_CHECK(session.snapshot().status == DirectoryStatus::Cancelled && pending.metadataPending);
  }

  void testMediaFacts(Pump& pump) {
    Fixture fixture;
    fixture.write("song.mp3", "audio");
    fixture.write("notes.txt", "text");
    std::atomic<int> probes = 0;
    DirectorySession session(
        0, {}, {}, [&probes](const std::string& path, const std::string&, const luciole::CancelToken&) {
          ++probes;
          if (path.ends_with(".mp3")) {
            return luciole::EntryMedia{.durationMicros = 12'000'000U, .bitsPerSecond = 128'000U};
          }
          return luciole::EntryMedia{};
        }
    );
    session.open(fixture.location());
    ready(pump, session);
    const auto initial = session.snapshot().entries;
    TEST_CHECK(!initial.isCatalogue() && initial.size() == 2);
    const auto indexOf = [](const luciole::DirectoryEntries& entries, const std::string& name) {
      for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries.brief(i).name == name) {
          return i;
        }
      }
      throw std::runtime_error("missing entry");
    };
    const auto song = indexOf(initial, "song.mp3"), notes = indexOf(initial, "notes.txt");
    // A visible media column requests the Media bit; the probed facts publish through an overlay.
    pump.until([&] {
      session.requestMetadata(song, initial.brief(song).id, luciole::EntryDetails::Media);
      const auto* known = session.snapshot().entries.known(song);
      return known && (known->queriedDetails & luciole::EntryDetails::Media) != 0;
    });
    const auto* facts = session.snapshot().entries.known(song);
    TEST_CHECK(facts->media && facts->media->durationMicros == 12'000'000U && facts->media->bitsPerSecond == 128'000U);
    TEST_CHECK(probes.load() == 1);
    // A non-media file answers as a completed unknown without invoking the probe.
    pump.until([&] {
      session.requestMetadata(notes, initial.brief(notes).id, luciole::EntryDetails::Media);
      const auto* known = session.snapshot().entries.known(notes);
      return known && (known->queriedDetails & luciole::EntryDetails::Media) != 0;
    });
    TEST_CHECK(!session.snapshot().entries.known(notes)->media);
    TEST_CHECK(probes.load() == 1);
    // Changing the file retires its retained facts; the next request probes again.
    fixture.write("song.mp3", "longer audio data");
    session.refresh();
    ready(pump, session);
    const auto rescanned = session.snapshot().entries;
    const auto rescannedSong = indexOf(rescanned, "song.mp3");
    pump.until([&] {
      session.requestMetadata(rescannedSong, rescanned.brief(rescannedSong).id, luciole::EntryDetails::Media);
      const auto* known = session.snapshot().entries.known(rescannedSong);
      return known && known->media && known->media->durationMicros == 12'000'000U;
    });
    TEST_CHECK(probes.load() == 2);
    // A catalogue listing reuses the retained fact without probing again. Small folders stay eager by design,
    // so the catalogue phase needs more than 512 names.
    for (int i = 0; i < 600; ++i) {
      fixture.write(std::format("pad{}", i));
    }
    session.setCatalogueEnabled(true);
    session.refresh();
    pump.until([&] { return session.snapshot().entries.isCatalogue(); });
    const auto listed = session.snapshot().entries;
    const auto listedSong = indexOf(listed, "song.mp3");
    pump.until([&] {
      session.requestMetadata(listedSong, listed.brief(listedSong).id, luciole::EntryDetails::Media);
      const auto* known = session.snapshot().entries.known(listedSong);
      return known && (known->queriedDetails & luciole::EntryDetails::Media) != 0;
    });
    TEST_CHECK(session.snapshot().entries.known(listedSong)->media->bitsPerSecond == 128'000U);
    TEST_CHECK(probes.load() == 2);
    // Search results reuse the listing's facts; the rest answers Unknown.
    luciole::DirectorySnapshot search;
    search.location = fixture.location();
    search.status = DirectoryStatus::Ready;
    auto searchSong = *session.snapshot().entries.known(listedSong);
    searchSong.media = nullptr;
    searchSong.queriedDetails = 0;
    luciole::DirectoryEntry deep;
    deep.place = luciole::EntryPlace(luciole::Location::fromPath((fixture.path / "sub" / "deep.mp4").native()));
    deep.name = "deep.mp4";
    deep.type = luciole::FileType::Regular;
    search.entries = std::vector<luciole::DirectoryEntry>{searchSong, deep};
    const auto projected = session.withSearchMedia(search);
    const auto projectedSong = indexOf(projected.entries, "song.mp3");
    const auto projectedDeep = indexOf(projected.entries, "deep.mp4");
    TEST_CHECK(projected.entries.known(projectedSong)->media->durationMicros == 12'000'000U);
    TEST_CHECK((projected.entries.known(projectedSong)->queriedDetails & luciole::EntryDetails::Media) != 0);
    TEST_CHECK(!projected.entries.known(projectedDeep)->media);
    TEST_CHECK((projected.entries.known(projectedDeep)->queriedDetails & luciole::EntryDetails::Media) != 0);
  }

  // Refresh retries empty probes but retains successful facts until the file changes.
  void testMediaFactsLifecycle(Pump& pump, std::string_view part) {
    Fixture fixture;
    fixture.write("song.mp3", "audio");
    std::atomic<int> probes = 0;
    DirectorySession session(0, {}, {}, [&, part](const std::string&, const std::string&, const luciole::CancelToken&) {
      const auto attempt = ++probes;
      if (part == "retry" && attempt == 1) {
        return luciole::EntryMedia{};
      }
      return luciole::EntryMedia{.track = static_cast<std::uint64_t>(attempt)};
    });
    const auto song = [&session] -> const luciole::DirectoryEntry* {
      const auto& entries = session.snapshot().entries;
      for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries.brief(i).name == "song.mp3") {
          session.requestMetadata(i, entries.brief(i).id, luciole::EntryDetails::Media);
          return entries.known(i);
        }
      }
      return nullptr;
    };
    const auto resolved = [&](std::uint64_t track) {
      pump.until([&] {
        const auto* entry = song();
        return entry && entry->media && entry->media->track == track;
      });
    };
    session.open(fixture.location());
    ready(pump, session);
    if (part == "retry") {
      pump.until([&] {
        const auto* entry = song();
        return entry && (entry->queriedDetails & luciole::EntryDetails::Media) != 0;
      });
      TEST_CHECK(!song()->media && probes.load() == 1);
      session.refresh();
      ready(pump, session);
      resolved(2);
      TEST_CHECK(probes.load() == 2);
      return;
    }
    resolved(1);
    if (part == "rescan") {
      // A changed listing publishes unchanged files with their facts, so a media sort never collapses.
      bool lost = false;
      session.setChangedCallback([&] {
        const auto& entries = session.snapshot().entries;
        for (std::size_t i = 0; i < entries.size(); ++i) {
          lost = lost || (entries.brief(i).name == "song.mp3" && !entries[i].media);
        }
      });
      fixture.write("other.txt");
      pump.until([&] { return session.snapshot().entries.size() == 2; });
      session.setChangedCallback({});
      TEST_CHECK(!lost && probes.load() == 1);
    } else if (part == "stop") {
      // Stop ends the pipeline; a later refresh starts it again.
      session.cancel();
      fixture.write("song.mp3", "longer audio");
      session.refresh();
      ready(pump, session);
      resolved(2);
    } else {
      // A catalogue re-queries facts in place; new contents retire the old answer.
      for (int i = 0; i < 600; ++i) {
        fixture.write(std::format("pad{}", i));
      }
      session.setCatalogueEnabled(true);
      session.refresh();
      pump.until([&] { return session.snapshot().entries.isCatalogue(); });
      resolved(1);
      fixture.write("song.mp3", "longer audio");
      resolved(2);
    }
  }

  void testPendingMediaReplacement(Pump& pump) {
    Fixture fixture;
    fixture.write("song.mp3");
    fixture.write("picture", "plain words\n");
    std::atomic<bool> started = false, release = false;
    DirectorySession session(0, {}, {}, [&](const std::string& path, const std::string&, const luciole::CancelToken&) {
      if (path.ends_with("song.mp3")) {
        started = true;
        release.wait(false);
        return luciole::EntryMedia{.track = 1};
      }
      return luciole::EntryMedia{.width = 64};
    });
    session.open(fixture.location());
    ready(pump, session);
    TEST_CHECK(entry(session, "picture").contentType == "text/plain");
    const auto request = [&] {
      const auto& entries = session.snapshot().entries;
      for (std::size_t i = 0; i < entries.size(); ++i) {
        session.requestMetadata(i, entries.brief(i).id, luciole::EntryDetails::Media);
      }
    };
    request();
    pump.until([&] { return started.load(); });
    // Replace the non-media row while its batch is waiting for the song.
    fixture.write("picture", std::string("\x89PNG\r\n\x1a\n", 8) + std::string(64, '\0'));
    session.refresh();
    ready(pump, session);
    TEST_CHECK(entry(session, "picture").contentType == "image/png");
    release = true;
    release.notify_one();
    pump.until([&] { return entry(session, "song.mp3").media != nullptr; });
    request();
    pump.until([&] { return entry(session, "picture").media != nullptr; });
    TEST_CHECK(entry(session, "picture").media->width == 64);
  }

  void testMediaFactsUnderChurn(Pump& pump) {
    Fixture fixture;
    fixture.write("song.mp3", "audio");
    fixture.write("notes.txt", "text");
    std::atomic<int> probes = 0;
    DirectorySession session(
        0, {}, {}, [&probes](const std::string& path, const std::string&, const luciole::CancelToken&) {
          ++probes;
          if (path.ends_with(".mp3")) {
            return luciole::EntryMedia{.durationMicros = 12'000'000U, .bitsPerSecond = 128'000U};
          }
          return luciole::EntryMedia{};
        }
    );
    session.open(fixture.location());
    ready(pump, session);
    // Sustained monitor events keep dirty true while rescans replace the listing; media facts must still resolve.
    std::atomic<bool> storming = true;
    std::thread storm([&] {
      for (int tick = 0; tick < 250 && storming.load(); ++tick) {
        fixture.write(std::format("churn{}", tick % 6));
        std::this_thread::sleep_for(10ms);
      }
      storming.store(false);
    });
    const auto resolve = [&](const std::string& name) -> std::optional<std::size_t> {
      const auto& entries = session.snapshot().entries;
      for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries.brief(i).name == name) {
          return i;
        }
      }
      return std::nullopt;
    };
    pump.until([&] {
      for (const auto* const name : {"song.mp3", "notes.txt"}) {
        if (const auto index = resolve(name)) {
          session.requestMetadata(*index, session.snapshot().entries.brief(*index).id, luciole::EntryDetails::Media);
        }
      }
      const auto song = resolve("song.mp3");
      const auto notes = resolve("notes.txt");
      const auto* songEntry = song ? session.snapshot().entries.known(*song) : nullptr;
      const auto* notesEntry = notes ? session.snapshot().entries.known(*notes) : nullptr;
      return songEntry
          && notesEntry
          && (songEntry->queriedDetails & luciole::EntryDetails::Media) != 0
          && (notesEntry->queriedDetails & luciole::EntryDetails::Media) != 0;
    });
    storming.store(false);
    storm.join();
    TEST_CHECK(probes.load() >= 1);
    const auto song = resolve("song.mp3");
    const auto* songEntry = session.snapshot().entries.known(*song);
    TEST_CHECK(songEntry->media && songEntry->media->durationMicros == 12'000'000U);
  }

  void testMediaPublicationCoalescing(Pump& pump) {
    Fixture fixture;
    constexpr int files = 80;
    for (int i = 0; i < files; ++i) {
      fixture.write(std::format("track{}.mp3", i), "audio");
    }
    DirectorySession session(0, {}, {}, [](const std::string&, const std::string&, const luciole::CancelToken&) {
      return luciole::EntryMedia{.durationMicros = 5'000'000U, .bitsPerSecond = 128'000U};
    });
    session.open(fixture.location());
    ready(pump, session);
    int publications = 0;
    int lastResolved = 0;
    session.setChangedCallback([&] {
      int resolved = 0;
      const auto& entries = session.snapshot().entries;
      for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto* known = entries.known(i);
        if (known && (known->queriedDetails & luciole::EntryDetails::Media) != 0) {
          ++resolved;
        }
      }
      if (resolved != lastResolved) {
        lastResolved = resolved;
        ++publications;
      }
    });
    const auto entries = session.snapshot().entries;
    std::vector<std::size_t> indexes;
    for (std::size_t i = 0; i < entries.size(); ++i) {
      if (entries.brief(i).name.ends_with(".mp3")) {
        indexes.push_back(i);
      }
    }
    TEST_CHECK(indexes.size() == files);
    for (const auto index : indexes) {
      const auto id = session.snapshot().entries.brief(index).id;
      session.requestMetadata(index, id, luciole::EntryDetails::Media);
    }
    pump.until([&] {
      return std::ranges::all_of(indexes, [&](std::size_t index) {
        const auto* known = session.snapshot().entries.known(index);
        return known && (known->queriedDetails & luciole::EntryDetails::Media) != 0;
      });
    });
    TEST_CHECK(publications >= 1);
    TEST_CHECK(publications < files / 8);
    const auto* known = session.snapshot().entries.known(indexes.front());
    TEST_CHECK(known && known->media && known->media->durationMicros == 5'000'000U);
    session.setChangedCallback({});
  }

  void testCatalogueContinuity() {
    Fixture fixture;
    for (int i = 0; i < 600; ++i) {
      fixture.write(std::format("file{}", i));
    }
    auto listing = luciole::listNativeFolder(fixture.path.native(), 0, nullptr, true);
    TEST_CHECK(listing.catalogue && !listing.unsupported);
    const auto& catalogue = *listing.catalogue;
    std::size_t index = 0;
    while (catalogue.brief(index).name != "file0") {
      ++index;
    }
    const std::array rows{index};
    auto check = luciole::validateCatalogueRows(catalogue, rows, nullptr);
    TEST_CHECK(!check.parentChanged && !check.unavailable && check.changed.empty());
    fs::rename(fixture.path / "file0", fixture.path / "held-old-file");
    fixture.write("file0", "replacement");
    check = luciole::validateCatalogueRows(catalogue, rows, nullptr);
    TEST_CHECK(!check.parentChanged && !check.unavailable && check.changed == std::vector{index});
    Fixture parent;
    fs::rename(fixture.path, parent.path / "held-old-folder");
    fs::create_directory(fixture.path);
    check = luciole::validateCatalogueRows(catalogue, rows, nullptr);
    TEST_CHECK(check.parentChanged && !check.unavailable);
  }

  // Children that cannot be inspected leave the listing to GIO, which reports what it can.
  void testNativeUnsupportedFallsBack(Pump& pump) {
    if (::geteuid() == 0) {
      return;
    }
    Fixture fixture;
    fs::create_directory(fixture.path / "closed");
    std::ofstream(fixture.path / "closed" / "inside") << "data";
    fs::permissions(fixture.path / "closed", fs::perms::owner_read | fs::perms::owner_write);
    const auto folder = fixture.path / "closed";
    TEST_CHECK(luciole::listNativeFolder(folder.native(), 0, nullptr).unsupported);
    DirectorySession session;
    session.open(Location::fromPath(folder.native()));
    ready(pump, session);
    TEST_CHECK(session.snapshot().entries.size() == 1 && !session.snapshot().entries.front().accessDeferred);
    TEST_CHECK(session.snapshot().entries.front().name == "inside");
    fs::permissions(fixture.path / "closed", fs::perms::owner_all);
  }

  // Following a link can hang on an unresponsive mount without end. The listing publishes and cancels without
  // waiting for it, links stay with the files until their targets are known, and hung checks hold only the shared
  // link workers.
  void testSlowLinkTarget(Pump& pump) {
    Fixture fixture;
    fs::create_directory(fixture.path / "folder");
    fs::create_directory_symlink("folder", fixture.path / "folder-link");
    fixture.write("file");
    struct Gate {
      std::mutex mutex;
      std::condition_variable released;
      bool open = false;
      std::atomic<int> waiting = 0;
    };
    const auto gate = std::make_shared<Gate>();
    const auto hanging = [gate](const std::string& path) {
      ++gate->waiting;
      std::unique_lock lock(gate->mutex);
      gate->released.wait(lock, [&] { return gate->open; });
      return luciole::linksToDirectory(path);
    };
    DirectorySession session(0, {}, hanging);
    session.open(fixture.location());
    ready(pump, session);
    pump.until([&] { return gate->waiting == 1; });
    TEST_CHECK(session.snapshot().status == DirectoryStatus::Ready && !linksToDirectory(session, "folder-link"));
    session.cancel();
    TEST_CHECK(session.snapshot().status == DirectoryStatus::Cancelled);
    // The cancelled check still hangs; the next listing completes without it, and its own check takes the other
    // link worker.
    session.open(fixture.location());
    ready(pump, session);
    pump.until([&] { return gate->waiting == 2; });
    TEST_CHECK(!linksToDirectory(session, "folder-link"));
    // With every link worker hung, other folders still list, and their links wait for a free worker.
    Fixture other;
    fs::create_directory(other.path / "folder");
    fs::create_directory_symlink("folder", other.path / "folder-link");
    DirectorySession waiting;
    waiting.open(other.location());
    ready(pump, waiting);
    TEST_CHECK(!linksToDirectory(waiting, "folder-link"));
    {
      const std::scoped_lock lock(gate->mutex);
      gate->open = true;
    }
    gate->released.notify_all();
    pump.until([&] { return linksToDirectory(session, "folder-link") && linksToDirectory(waiting, "folder-link"); });
    TEST_CHECK(gate->waiting == 2);
    // A rescan keeps the known target kind while it checks the link again, so the link does not jump to the files.
    session.refresh();
    TEST_CHECK(session.snapshot().status == DirectoryStatus::Loading);
    ready(pump, session);
    TEST_CHECK(linksToDirectory(session, "folder-link"));
    TEST_CHECK(*entry(session, "folder-link").icon == *entry(session, "folder").icon);
    fs::remove(fixture.path / "folder-link");
    fs::create_symlink("file", fixture.path / "folder-link");
    session.refresh();
    ready(pump, session);
    // The link pass sets the target kind and the target's icon together.
    pump.until([&] { return !linksToDirectory(session, "folder-link"); });
    TEST_CHECK(*entry(session, "folder-link").icon == *entry(session, "file").icon);
  }

  // A link pass that answers after a newer one started must not restore the target kinds it read earlier.
  void testLateLinkPassIsDropped(Pump& pump) {
    Fixture fixture;
    // The target lies outside the listed folder, so its creation triggers no rescan.
    Fixture external;
    const auto target = external.path / "folder";
    fs::create_directory_symlink(target, fixture.path / "folder-link");
    struct Gate {
      std::atomic<int> started = 0;
      std::atomic<bool> open = false;
    };
    const auto gate = std::make_shared<Gate>();
    DirectorySession session(0, {}, [gate](const std::string& path) {
      const bool directory = luciole::linksToDirectory(path);
      if (++gate->started == 1) {
        gate->open.wait(false);
      }
      return directory;
    });
    session.open(fixture.location());
    ready(pump, session);
    pump.until([&] { return gate->started == 1; });
    fs::create_directory(target);
    session.recheckLinks();
    pump.until([&] { return linksToDirectory(session, "folder-link"); });
    gate->open = true;
    gate->open.notify_all();
    const auto settled = std::chrono::steady_clock::now() + 80ms;
    pump.until([&] { return std::chrono::steady_clock::now() >= settled; });
    TEST_CHECK(linksToDirectory(session, "folder-link"));
  }

  void testNetworkFilesystem() {
    const Fixture fixture;
    TEST_CHECK(!luciole::networkFilesystem(fixture.path.native()));
    TEST_CHECK(luciole::networkFilesystem((fixture.path / "missing").native()));
    constexpr std::uint32_t kFuse = 0x65735546;
    const dev_t disk = makedev(8, 1);
    const dev_t anonymous = makedev(0, 63);
    struct statfs filesystem{};
    filesystem.f_type = kFuse;
    TEST_CHECK(luciole::networkFilesystem(filesystem, anonymous));
    TEST_CHECK(!luciole::networkFilesystem(filesystem, disk));
    filesystem.f_type = NFS_SUPER_MAGIC;
    TEST_CHECK(luciole::networkFilesystem(filesystem, anonymous));
    filesystem.f_type = EXT4_SUPER_MAGIC;
    TEST_CHECK(!luciole::networkFilesystem(filesystem, disk));
  }

  void testFocusedStampPollingAndIdentityPreservation(Pump& pump) {
    Fixture fixture;
    fixture.write("keep.txt", "keep");
    fixture.write("replace.txt", "before");

    DirectorySession session;
    session.setProbePolicy({
        .networkCheck = [](const std::string&) { return true; },
        .minInterval = 30ms,
        .maxInterval = 60ms,
        .skipLocalMonitor = true,
        .onProbe = {},
    });
    session.open(fixture.location());
    ready(pump, session);
    pump.until([&session] { return !session.snapshot().metadataLoading; });
    TEST_CHECK(!session.monitored());
    const auto keepId = entry(session, "keep.txt").id;
    const auto replaceId = entry(session, "replace.txt").id;

    // Unfocused/hidden sessions must never poll or trigger rescans.
    const auto idleGeneration = session.snapshot().generation;
    fixture.write("added-while-unfocused.txt", "hello");
    // Give the addition a distinct directory stamp even within one filesystem clock tick.
    test::backdate(fixture.path);
    const auto waitEnd = std::chrono::steady_clock::now() + 140ms;
    pump.until([&waitEnd] { return std::chrono::steady_clock::now() >= waitEnd; });
    TEST_CHECK(session.snapshot().generation == idleGeneration);
    TEST_CHECK(!hasEntry(session, "added-while-unfocused.txt"));

    // Focusing immediately probes the directory stamp, refreshes silently and keeps untouched IDs.
    session.setPollingActive(true);
    pump.until([&session] { return hasEntry(session, "added-while-unfocused.txt"); });
    TEST_CHECK(entry(session, "keep.txt").id == keepId);
    TEST_CHECK(entry(session, "replace.txt").id == replaceId);

    // Replacing a file via atomic rename guarantees a fresh inode on ext4/overlayfs so the session assigns a fresh ID.
    fixture.write("replace.tmp", "after-replacement");
    fs::rename(fixture.path / "replace.tmp", fixture.path / "replace.txt");
    pump.until([&session, replaceId] {
      return hasEntry(session, "replace.txt")
          && entry(session, "replace.txt").size == 17
          && entry(session, "replace.txt").id != replaceId;
    });
    TEST_CHECK(entry(session, "keep.txt").id == keepId);

    // Unchanged probes and silent revalidations keep the same generation and never republish entries.
    pump.until([&session] { return !session.snapshot().metadataLoading; });
    const auto stableGeneration = session.snapshot().generation;
    auto lastFreeBytes = session.snapshot().metadata.filesystem.freeBytes;
    const auto stableAccess = session.snapshot().metadata.access;
    unsigned unexpectedCallbacks = 0;
    session.setChangedCallback([&] {
      const auto currentFree = session.snapshot().metadata.filesystem.freeBytes;
      if (session.snapshot().generation != stableGeneration
          || session.snapshot().metadata.access != stableAccess
          || currentFree == lastFreeBytes) {
        ++unexpectedCallbacks;
      }
      lastFreeBytes = currentFree;
    });
    session.revalidate();
    const auto quietEnd = std::chrono::steady_clock::now() + 140ms;
    pump.until([&quietEnd] { return std::chrono::steady_clock::now() >= quietEnd; });
    TEST_CHECK(unexpectedCallbacks == 0 && session.snapshot().generation == stableGeneration);

    // Leaving focus stops polling completely.
    session.setChangedCallback({});
    session.setPollingActive(false);
    fixture.write("added-after-unfocus.txt", "later");
    const auto unfocusedEnd = std::chrono::steady_clock::now() + 140ms;
    pump.until([&unfocusedEnd] { return std::chrono::steady_clock::now() >= unfocusedEnd; });
    TEST_CHECK(!hasEntry(session, "added-after-unfocus.txt"));
  }

  void testVisiblePollingDeferralAndInPlaceEdits(Pump& pump) {
    Fixture fixture;
    fixture.write("watched.txt", "1234");
    fixture.write("other.txt", "abc");

    std::atomic<unsigned> probeCount{0};
    DirectorySession::ProbePolicy policy{
        .networkCheck = [](const std::string&) { return true; },
        .minInterval = 30ms,
        .maxInterval = 60ms,
        .skipLocalMonitor = true,
        .onProbe = [&probeCount] { ++probeCount; },
    };

    DirectorySession first;
    DirectorySession second;
    first.setProbePolicy(policy);
    second.setProbePolicy(policy);
    first.open(fixture.location());
    second.open(fixture.location());
    ready(pump, first);
    ready(pump, second);
    pump.until([&] { return !first.snapshot().metadataLoading && !second.snapshot().metadataLoading; });

    const auto watchedIdFirst = entry(first, "watched.txt").id;
    const auto watchedIdSecond = entry(second, "watched.txt").id;
    first.setVisibleEntries({watchedIdFirst});
    second.setVisibleEntries({watchedIdSecond});

    // Shared polling updates both views while deduplicating probes across sessions on the same URI.
    first.setPollingActive(true);
    second.setPollingActive(true);
    {
      std::ofstream out(fixture.path / "watched.txt", std::ios::binary | std::ios::app);
      out << "567890";
    }
    pump.until([&] { return entry(first, "watched.txt").size == 10 && entry(second, "watched.txt").size == 10; });
    TEST_CHECK(entry(first, "watched.txt").id == watchedIdFirst);
    TEST_CHECK(entry(second, "watched.txt").id == watchedIdSecond);
    TEST_CHECK(probeCount.load() >= 1);

    // Deferring updates during an active drag or open context menu freezes rows until the gesture ends.
    first.setUpdatesDeferred(true);
    const auto deferredGeneration = first.snapshot().generation;
    fixture.write("during-drag.txt", "hold");
    pump.until([&] { return hasEntry(second, "during-drag.txt"); });
    TEST_CHECK(first.snapshot().generation == deferredGeneration && !hasEntry(first, "during-drag.txt"));
    first.setUpdatesDeferred(false);
    pump.until([&] { return hasEntry(first, "during-drag.txt"); });

    // Targeted child revalidation patches one file in place without swallowing an unrelated creation's parent stamp.
    first.setPollingActive(false);
    second.setPollingActive(false);
    const auto otherId = entry(first, "other.txt").id;
    {
      std::ofstream out(fixture.path / "other.txt", std::ios::binary | std::ios::app);
      out << "defgh";
    }
    fixture.write("unannounced.txt", "new");
    first.revalidateChildren({"other.txt"}, true);
    pump.until([&] { return entry(first, "other.txt").size == 8; });
    TEST_CHECK(entry(first, "other.txt").id == otherId && !hasEntry(first, "unannounced.txt"));
    first.setPollingActive(true);
    pump.until([&] { return hasEntry(first, "unannounced.txt"); });
    first.setPollingActive(false);

    // In-flight patches started right before deferral do not publish until the gesture ends.
    {
      std::ofstream out(fixture.path / "other.txt", std::ios::binary | std::ios::app);
      out << "ijkl";
    }
    const auto preDeferGen = first.snapshot().generation;
    first.revalidateChildren({"other.txt"}, true);
    first.setUpdatesDeferred(true);
    const auto deferEnd = std::chrono::steady_clock::now() + 120ms;
    pump.until([&deferEnd] { return std::chrono::steady_clock::now() >= deferEnd; });
    TEST_CHECK(first.snapshot().generation == preDeferGen && entry(first, "other.txt").size == 8);
    first.setUpdatesDeferred(false);
    pump.until([&] { return entry(first, "other.txt").size == 12; });

    // Shared child probes compare observed metadata against each subscriber's own snapshot, not one shared baseline.
    {
      Fixture skewFixture;
      skewFixture.write("shared.txt", "123");
      DirectorySession::ProbePolicy skewPolicy{
          .networkCheck = [](const std::string&) { return true; },
          .minInterval = 25ms,
          .maxInterval = 50ms,
          .skipLocalMonitor = true,
          .onProbe = {},
      };
      DirectorySession stalePane;
      stalePane.setProbePolicy(skewPolicy);
      stalePane.open(skewFixture.location());
      ready(pump, stalePane);
      TEST_CHECK(entry(stalePane, "shared.txt").size == 3);

      {
        std::ofstream out(skewFixture.path / "shared.txt", std::ios::binary | std::ios::app);
        out << "45678901";
      }
      DirectorySession freshPane;
      freshPane.setProbePolicy(skewPolicy);
      freshPane.open(skewFixture.location());
      ready(pump, freshPane);
      TEST_CHECK(entry(freshPane, "shared.txt").size == 11);

      stalePane.setVisibleEntries({entry(stalePane, "shared.txt").id});
      freshPane.setVisibleEntries({entry(freshPane, "shared.txt").id});
      freshPane.setPollingActive(true);
      stalePane.setPollingActive(true);
      pump.until([&] { return entry(stalePane, "shared.txt").size == 11; });
    }

    // Monitored local rescans respect gesture deferral and publish cleanly once updates resume.
    {
      Fixture localFixture;
      localFixture.write("visible.txt", "ok");
      DirectorySession localSession;
      localSession.open(localFixture.location());
      ready(pump, localSession);
      TEST_CHECK(localSession.monitored() && !entry(localSession, "visible.txt").hidden);

      localSession.setUpdatesDeferred(true);
      const auto genBefore = localSession.snapshot().generation;
      localFixture.write(".hidden", "visible.txt\n");
      const auto holdEnd = std::chrono::steady_clock::now() + 140ms;
      pump.until([&holdEnd] { return std::chrono::steady_clock::now() >= holdEnd; });
      TEST_CHECK(localSession.snapshot().generation == genBefore && !entry(localSession, "visible.txt").hidden);
      localSession.setUpdatesDeferred(false);
      pump.until([&] {
        return localSession.snapshot().status == DirectoryStatus::Ready && entry(localSession, "visible.txt").hidden;
      });

      // Starting deferral while a pending rescan timer is armed must hold the update and flush it once deferral ends.
      const auto armedGen = localSession.snapshot().generation;
      localFixture.write("armed-before-defer.txt", "pending");
      // Pump briefly so the inotify event arms the 80 ms debounce timer before deferral cancels it.
      const auto armEnd = std::chrono::steady_clock::now() + 10ms;
      pump.until([&armEnd] { return std::chrono::steady_clock::now() >= armEnd; });
      localSession.setUpdatesDeferred(true);
      const auto deferredEnd = std::chrono::steady_clock::now() + 140ms;
      pump.until([&deferredEnd] { return std::chrono::steady_clock::now() >= deferredEnd; });
      TEST_CHECK(localSession.snapshot().generation == armedGen && !hasEntry(localSession, "armed-before-defer.txt"));
      localSession.setUpdatesDeferred(false);
      pump.until([&] {
        return localSession.snapshot().status == DirectoryStatus::Ready
            && hasEntry(localSession, "armed-before-defer.txt");
      });
    }

    // Local inotify rescan on a non-automount network mount keeps the directory stamp synchronized across probes.
    {
      Fixture netFixture;
      netFixture.write("seed.txt", "123");
      DirectorySession netSession;
      netSession.setProbePolicy({
          .networkCheck = [](const std::string&) { return true; },
          .minInterval = 30ms,
          .maxInterval = 60ms,
          .skipLocalMonitor = false,
          .onProbe = {},
      });
      netSession.open(netFixture.location());
      ready(pump, netSession);
      pump.until([&] { return !netSession.snapshot().metadataLoading; });
      netSession.setPollingActive(true);
      netFixture.write("local-edit.txt", "ok");
      pump.until([&] { return hasEntry(netSession, "local-edit.txt") && !netSession.snapshot().metadataLoading; });
      const auto settledGen = netSession.snapshot().generation;
      const auto quietEnd = std::chrono::steady_clock::now() + 140ms;
      pump.until([&quietEnd] { return std::chrono::steady_clock::now() >= quietEnd; });
      TEST_CHECK(netSession.snapshot().generation == settledGen);
    }
  }

  void testUnstampedFallbackEnumeration(Pump& pump) {
    Fixture fixture;
    DirectorySession first;
    DirectorySession second;
    std::atomic<unsigned> firstProbes{0};
    DirectorySession::ProbePolicy policy{
        .networkCheck = [](const std::string&) { return true; },
        .minInterval = 20ms,
        .maxInterval = 40ms,
        .fallbackMinInterval = 60ms,
        .fallbackMaxInterval = 120ms,
        .skipLocalMonitor = true,
        .forceUnstamped = true,
        .onProbe = [&firstProbes] { ++firstProbes; },
    };
    first.setProbePolicy(policy);
    policy.onProbe = {};
    second.setProbePolicy(policy);

    first.open(fixture.location());
    second.open(fixture.location());
    ready(pump, first);
    ready(pump, second);
    TEST_CHECK(first.snapshot().entries.empty() && second.snapshot().entries.empty());

    // Empty unstamped folders still poll via the slower shared fallback enumeration and notice new files.
    first.setPollingActive(true);
    second.setPollingActive(true);
    fixture.write("added-to-empty.txt", "first");
    pump.until([&] { return hasEntry(first, "added-to-empty.txt") && hasEntry(second, "added-to-empty.txt"); });
    TEST_CHECK(firstProbes.load() >= 1);

    // Populated unstamped folders also notice subsequent creations and deletions without F5.
    fixture.write("added-to-populated.txt", "second");
    pump.until([&] { return hasEntry(first, "added-to-populated.txt") && hasEntry(second, "added-to-populated.txt"); });
    fs::remove(fixture.path / "added-to-empty.txt");
    pump.until([&] { return !hasEntry(first, "added-to-empty.txt") && !hasEntry(second, "added-to-empty.txt"); });

    // Unchanged fallback enumerations must not republish entries or bump generation.
    const auto stableGenFirst = first.snapshot().generation;
    const auto stableGenSecond = second.snapshot().generation;
    const auto quietEnd = std::chrono::steady_clock::now() + 180ms;
    pump.until([&quietEnd] { return std::chrono::steady_clock::now() >= quietEnd; });
    TEST_CHECK(first.snapshot().generation == stableGenFirst && second.snapshot().generation == stableGenSecond);
  }

  void testMultiViewportChildRotation(Pump& pump) {
    Fixture fixture;
    constexpr std::size_t kTotal = 64;
    for (std::size_t i = 0; i < kTotal; ++i) {
      fixture.write(std::format("item-{:02}.txt", i), "abc");
    }

    DirectorySession first;
    DirectorySession second;
    const DirectorySession::ProbePolicy policy{
        .networkCheck = [](const std::string&) { return true; },
        .minInterval = 15ms,
        .maxInterval = 30ms,
        .fallbackMinInterval = 60'000ms,
        .fallbackMaxInterval = 60'000ms,
        .skipLocalMonitor = true,
        .forceUnstamped = false,
        .onProbe = {},
    };
    first.setProbePolicy(policy);
    second.setProbePolicy(policy);
    first.open(fixture.location());
    second.open(fixture.location());
    ready(pump, first);
    ready(pump, second);

    // Two panes tracking 32 disjoint entries each must rotate across all 64 entries instead of dropping half.
    std::vector<std::uint64_t> firstVisible;
    std::vector<std::uint64_t> secondVisible;
    firstVisible.reserve(32);
    secondVisible.reserve(32);
    for (std::size_t i = 0; i < 32; ++i) {
      firstVisible.push_back(entry(first, std::format("item-{:02}.txt", i)).id);
      secondVisible.push_back(entry(second, std::format("item-{:02}.txt", i + 32)).id);
    }
    first.setVisibleEntries(std::move(firstVisible));
    second.setVisibleEntries(std::move(secondVisible));
    first.setPollingActive(true);
    second.setPollingActive(true);

    // Edit the last tracked entry in each pane (indices 31 and 63, previously truncated past 16 per pane).
    for (const auto* name : {"item-31.txt", "item-63.txt"}) {
      std::ofstream out(fixture.path / name, std::ios::binary | std::ios::app);
      out << "def";
    }
    pump.until([&] { return entry(first, "item-31.txt").size == 6 && entry(second, "item-63.txt").size == 6; });
  }

  void testCatalogueForcedFactDeferral(Pump& pump) {
    Fixture fixture;
    for (int i = 0; i < 520; ++i) {
      fixture.write(std::format("file-{:04}.txt", i), "abc");
    }

    DirectorySession session;
    session.setCatalogueEnabled(true);
    session.setProbePolicy({
        .networkCheck = [](const std::string&) { return true; },
        .minInterval = 60'000ms,
        .maxInterval = 60'000ms,
        .fallbackMinInterval = 60'000ms,
        .fallbackMaxInterval = 60'000ms,
        .skipLocalMonitor = true,
        .forceUnstamped = false,
        .onProbe = {},
    });
    session.open(fixture.location());
    ready(pump, session);
    TEST_CHECK(session.snapshot().entries.isCatalogue());

    std::size_t targetIndex = session.snapshot().entries.size();
    for (std::size_t i = 0; i < session.snapshot().entries.size(); ++i) {
      if (session.snapshot().entries.brief(i).name == "file-0000.txt") {
        targetIndex = i;
        break;
      }
    }
    TEST_CHECK(targetIndex < session.snapshot().entries.size());
    session.requestMetadata(targetIndex, session.snapshot().entries.brief(targetIndex).id);
    pump.until([&] {
      const auto* known = session.snapshot().entries.known(targetIndex);
      return known != nullptr && known->size == 3;
    });

    {
      std::ofstream out(fixture.path / "file-0000.txt", std::ios::binary | std::ios::trunc);
      out << "123456789";
    }
    // Start a targeted catalogue metadata refresh, then defer updates before it finishes.
    session.revalidateChildren({"file-0000.txt"}, true);
    session.setUpdatesDeferred(true);
    const auto holdEnd = std::chrono::steady_clock::now() + 140ms;
    pump.until([&holdEnd] { return std::chrono::steady_clock::now() >= holdEnd; });
    const auto* held = session.snapshot().entries.known(targetIndex);
    TEST_CHECK(held != nullptr && held->size == 3);

    session.setUpdatesDeferred(false);
    pump.until([&] {
      const auto* refreshed = session.snapshot().entries.known(targetIndex);
      return refreshed != nullptr && refreshed->size == 9;
    });
  }

  void testSymlinkSilentRevalidation(Pump& pump) {
    Fixture fixture;
    Fixture external;
    const auto targetDir = external.path / "created-later";
    fixture.write("keep.txt", "ok");
    fs::create_symlink(targetDir, fixture.path / "link");

    DirectorySession session;
    session.setProbePolicy({
        .networkCheck = [](const std::string&) { return true; },
        .minInterval = 60'000ms,
        .maxInterval = 60'000ms,
        .fallbackMinInterval = 60'000ms,
        .fallbackMaxInterval = 60'000ms,
        .skipLocalMonitor = true,
        .forceUnstamped = false,
        .onProbe = {},
    });
    session.open(fixture.location());
    ready(pump, session);
    const auto initialSettle = std::chrono::steady_clock::now() + 80ms;
    pump.until([&initialSettle] { return std::chrono::steady_clock::now() >= initialSettle; });
    TEST_CHECK(hasEntry(session, "link") && !linksToDirectory(session, "link"));

    // Creating the symlink's target directory outside this folder leaves the listing unchanged, yet silent
    // revalidation must recheck link targets and update linksToDirectory.
    const auto writeIcon = [&] {
      std::ofstream file(targetDir / ".directory");
      file << "[Desktop Entry]\nIcon=folder-cloud\n";
      TEST_CHECK(file.good());
    };
    fs::create_directory(targetDir);
    writeIcon();
    session.revalidate();
    pump.until([&] { return linksToDirectory(session, "link"); });

    // A mounted drive can make the target reachable without any change in this folder: the mount-change path
    // rechecks the links and updates both their target kind and icon.
    fs::remove_all(targetDir);
    session.recheckLinks();
    pump.until([&] { return !linksToDirectory(session, "link") && iconName(session, "link") == "inode-symlink"; });
    fs::create_directory(targetDir);
    writeIcon();
    session.recheckLinks();
    pump.until([&] { return linksToDirectory(session, "link") && iconName(session, "link") == "folder-cloud"; });

    // Removing the target directory must flip it back to dangling on the next silent revalidation.
    fs::remove_all(targetDir);
    session.revalidate();
    pump.until([&] { return !linksToDirectory(session, "link") && iconName(session, "link") == "inode-symlink"; });
  }

  void testGvfsProviderUnstampedFallback(Pump& pump) {
    Fixture fixture;
    DirectorySession first;
    DirectorySession second;
    std::atomic<unsigned> probeCount{0};
    DirectorySession::ProbePolicy policy{
        .networkCheck = [](const std::string&) { return true; },
        .minInterval = 20ms,
        .maxInterval = 40ms,
        .fallbackMinInterval = 60ms,
        .fallbackMaxInterval = 120ms,
        .skipLocalMonitor = true,
        .forceUnstamped = true,
        .forceProviderProbe = true,
        .onProbe = [&probeCount] { ++probeCount; },
    };
    first.setProbePolicy(policy);
    policy.onProbe = {};
    second.setProbePolicy(policy);

    first.open(fixture.location());
    second.open(fixture.location());
    ready(pump, first);
    ready(pump, second);
    TEST_CHECK(first.snapshot().entries.empty() && second.snapshot().entries.empty());

    // Exercises probeGvfs -> probeGvfsFallbackEnum directly for empty and populated unstamped provider folders.
    first.setPollingActive(true);
    second.setPollingActive(true);
    fixture.write("added-to-empty.txt", "first");
    pump.until([&] { return hasEntry(first, "added-to-empty.txt") && hasEntry(second, "added-to-empty.txt"); });
    TEST_CHECK(probeCount.load() >= 1);

    const auto watchedId = entry(first, "added-to-empty.txt").id;
    first.setVisibleEntries({watchedId});
    fixture.write("added-to-populated.txt", "second");
    pump.until([&] { return hasEntry(first, "added-to-populated.txt") && hasEntry(second, "added-to-populated.txt"); });

    // In-place edits on tracked visible children are observed without churn to the entry ID.
    {
      std::ofstream out(fixture.path / "added-to-empty.txt", std::ios::binary | std::ios::app);
      out << "-edit";
    }
    pump.until([&] { return entry(first, "added-to-empty.txt").size == 10; });
    TEST_CHECK(entry(first, "added-to-empty.txt").id == watchedId);

    fs::remove(fixture.path / "added-to-empty.txt");
    pump.until([&] { return !hasEntry(first, "added-to-empty.txt") && !hasEntry(second, "added-to-empty.txt"); });

    // Unchanged provider fallback ticks must not bump generation.
    const auto stableGenFirst = first.snapshot().generation;
    const auto stableGenSecond = second.snapshot().generation;
    const auto quietEnd = std::chrono::steady_clock::now() + 180ms;
    pump.until([&quietEnd] { return std::chrono::steady_clock::now() >= quietEnd; });
    TEST_CHECK(first.snapshot().generation == stableGenFirst && second.snapshot().generation == stableGenSecond);
  }

  void testUnstampedLargeDirectoryDeletion(Pump& pump) {
    Fixture fixture;
    constexpr std::size_t kTotal = 10'020;
    const int dirfd = ::open(fixture.path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    TEST_CHECK(dirfd >= 0);
    for (std::size_t i = 0; i < kTotal; ++i) {
      const auto name = std::format("f{:05}.txt", i);
      const int fd = ::openat(dirfd, name.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
      TEST_CHECK(fd >= 0);
      ::close(fd);
    }
    ::close(dirfd);

    // First verify native unstamped fallback catches deletions strictly past entry 10,000.
    {
      DirectorySession nativeSession;
      nativeSession.setCatalogueEnabled(true);
      nativeSession.setProbePolicy({
          .networkCheck = [](const std::string&) { return true; },
          .minInterval = 20ms,
          .maxInterval = 40ms,
          .fallbackMinInterval = 60ms,
          .fallbackMaxInterval = 120ms,
          .skipLocalMonitor = true,
          .forceUnstamped = true,
          .onProbe = {},
      });
      nativeSession.open(fixture.location());
      ready(pump, nativeSession);
      TEST_CHECK(nativeSession.snapshot().entries.size() == kTotal);
      const std::string tailName(nativeSession.snapshot().entries.brief(10'015).name);
      nativeSession.setPollingActive(true);
      fs::remove(fixture.path / tailName);
      pump.until([&] { return nativeSession.snapshot().entries.size() == kTotal - 1; });
      TEST_CHECK(!hasEntry(nativeSession, tailName));
    }

    // Also verify the GIO provider fallback enumerator catches deletions strictly past entry 10,000.
    {
      DirectorySession providerSession;
      providerSession.setCatalogueEnabled(true);
      providerSession.setProbePolicy({
          .networkCheck = [](const std::string&) { return true; },
          .minInterval = 20ms,
          .maxInterval = 40ms,
          .fallbackMinInterval = 60ms,
          .fallbackMaxInterval = 120ms,
          .skipLocalMonitor = true,
          .forceUnstamped = true,
          .forceProviderProbe = true,
          .onProbe = {},
      });
      providerSession.open(fixture.location());
      ready(pump, providerSession);
      TEST_CHECK(providerSession.snapshot().entries.size() == kTotal - 1);
      const std::string tailName(providerSession.snapshot().entries.brief(10'010).name);
      providerSession.setPollingActive(true);
      fs::remove(fixture.path / tailName);
      pump.until([&] { return providerSession.snapshot().entries.size() == kTotal - 2; });
      TEST_CHECK(!hasEntry(providerSession, tailName));
    }
  }

  void testProviderStaticStampReconciliation(Pump& pump) {
    Fixture fixture;
    fixture.write("seed.txt", "abc");

    DirectorySession session;
    auto makePolicy = [](bool staticStamp) {
      return DirectorySession::ProbePolicy{
          .networkCheck = [](const std::string&) { return true; },
          .minInterval = 20ms,
          .maxInterval = 40ms,
          .fallbackMinInterval = 40ms,
          .fallbackMaxInterval = 80ms,
          .reconcileMinInterval = 500ms,
          .reconcileMaxInterval = 1000ms,
          .skipLocalMonitor = true,
          .forceStaticStamp = staticStamp,
          .forceProviderProbe = true,
          .onProbe = {},
      };
    };
    session.setProbePolicy(makePolicy(true));
    session.open(fixture.location());
    ready(pump, session);
    TEST_CHECK(hasEntry(session, "seed.txt"));

    // First external change is caught via slow reconciliation and promotes the session to the faster fallback cadence.
    session.setPollingActive(true);
    fixture.write("external-added-1.txt", "hello");
    pump.until([&] { return hasEntry(session, "external-added-1.txt"); });

    // The promoted cadence must survive the single-pane silent rescan (which unsubscribes and recreates the entry).
    const auto secondStart = std::chrono::steady_clock::now();
    fixture.write("external-added-2.txt", "world");
    pump.until([&] { return hasEntry(session, "external-added-2.txt"); });
    const auto secondElapsed = std::chrono::steady_clock::now() - secondStart;
    TEST_CHECK(secondElapsed < 320ms);

    // Observing a real directory stamp change must reset the learned non-authoritative state back to slow cadence.
    fixture.write("real-stamp-change.txt", "sync");
    session.setProbePolicy(makePolicy(false));
    pump.until([&] { return hasEntry(session, "real-stamp-change.txt"); });

    // Re-enabling a static stamp after the reset must wait for reconcileMinInterval rather than fallbackMinInterval.
    session.setPollingActive(false);
    session.setProbePolicy(makePolicy(true));
    session.setPollingActive(true);
    fixture.write("after-reset.txt", "later");
    const auto earlyEnd = std::chrono::steady_clock::now() + 200ms;
    pump.until([&earlyEnd] { return std::chrono::steady_clock::now() >= earlyEnd; });
    TEST_CHECK(!hasEntry(session, "after-reset.txt"));
    pump.until([&] { return hasEntry(session, "after-reset.txt"); });

    // Unchanged reconciliation ticks must not republish entries or bump generation.
    const auto stableGen = session.snapshot().generation;
    const auto quietEnd = std::chrono::steady_clock::now() + 180ms;
    pump.until([&quietEnd] { return std::chrono::steady_clock::now() >= quietEnd; });
    TEST_CHECK(session.snapshot().generation == stableGen);
  }

  void testUnpolledReadRecovery(Pump& pump, bool monitored) {
    Fixture fixture;
    fixture.write("item.txt");
    int attempts = 0;
    int failures = 1;
    DirectorySession session;
    DirectorySession::ProbePolicy policy;
    policy.skipLocalMonitor = !monitored;
    policy.backgroundScanErrorOverride = [&] -> std::optional<luciole::FileError> {
      ++attempts;
      if (failures > 0) {
        --failures;
        return luciole::FileError{luciole::FileErrorKind::Unavailable, "temporary read failure"};
      }
      return std::nullopt;
    };
    session.setProbePolicy(std::move(policy));
    session.open(fixture.location());
    ready(pump, session);
    TEST_CHECK(session.monitored() == monitored);

    // Without a monitor, only the retry can pick up this change.
    if (!monitored) {
      fixture.write("added.txt");
    }
    session.revalidate();
    pump.until([&] { return attempts == 1; });
    TEST_CHECK(session.snapshot().status == DirectoryStatus::Ready && hasEntry(session, "item.txt"));
    pump.until([&] { return attempts == 2; });
    TEST_CHECK(session.snapshot().status == DirectoryStatus::Ready && hasEntry(session, "item.txt"));
    if (!monitored) {
      TEST_CHECK(hasEntry(session, "added.txt"));
    }

    failures = 2;
    session.revalidate();
    pump.until([&] { return session.snapshot().status == DirectoryStatus::Error; });
    TEST_CHECK(attempts == 4 && session.snapshot().error->kind == luciole::FileErrorKind::Unavailable);
  }

  void testAutomountRecoveryAndVisibilityRemount(Pump& pump) {
    Fixture fixture;
    fixture.write("seed.txt", "abc");

    auto mounted = std::make_shared<std::atomic<bool>>(true);
    auto device = std::make_shared<std::atomic<std::uint64_t>>(100);
    int probes = 0;

    const DirectorySession::ProbePolicy policy{
        .networkCheck = [](const std::string&) { return true; },
        .minInterval = 20ms,
        .maxInterval = 40ms,
        .skipLocalMonitor = true,
        .forceStaticStamp = true,
        .forceAutomount = true,
        .automountMountedCheck = [mounted] { return mounted->load(); },
        .probeDeviceOverride = [device] -> std::optional<std::uint64_t> { return device->load(); },
        .onProbe = [&probes] { ++probes; },
    };

    DirectorySession first;
    first.setProbePolicy(policy);
    first.open(fixture.location());
    ready(pump, first);
    TEST_CHECK(first.automount() && !first.monitored());
    TEST_CHECK(first.folderIdentity() && first.folderIdentity()->device == 100);

    // First mounted probe clears the visibility-return remount flag.
    first.setPollingActive(true);
    pump.until([&] { return probes >= 1; });

    // Remounting with the same device and stamp must still refresh the listing.
    mounted->store(false);
    const int beforeUnmounted = probes;
    pump.until([&] { return probes >= beforeUnmounted + 2; });
    fixture.write("remounted-same-dev.txt", "same");
    mounted->store(true);
    pump.until([&] { return hasEntry(first, "remounted-same-dev.txt"); });

    // Returning to a hidden tab attempts one silent remount.
    first.setPollingActive(false);
    mounted->store(false);
    fixture.write("arrived-while-hidden.txt", "hidden");
    first.setPollingActive(true);
    pump.until([&] { return hasEntry(first, "arrived-while-hidden.txt"); });

    const auto stableGen = first.snapshot().generation;
    const int afterRemountProbes = probes;
    pump.until([&] { return probes >= afterRemountProbes + 2; });
    TEST_CHECK(first.snapshot().generation == stableGen);

    // A changed device must refresh both panes sharing the same probe.
    mounted->store(true);
    DirectorySession second;
    second.setProbePolicy(policy);
    second.open(fixture.location());
    ready(pump, second);
    second.setPollingActive(true);
    TEST_CHECK(second.folderIdentity() && second.folderIdentity()->device == 100);

    fixture.write("new-device.txt", "dev200");
    device->store(200);
    pump.until([&] {
      return hasEntry(first, "new-device.txt")
          && hasEntry(second, "new-device.txt")
          && first.folderIdentity()
          && first.folderIdentity()->device == 200
          && second.folderIdentity()
          && second.folderIdentity()->device == 200;
    });

    // Hiding one subscriber leaves the remaining visible subscriber polling.
    first.setPollingActive(false);
    fixture.write("second-still-live.txt", "ok");
    device->store(201);
    pump.until([&] { return hasEntry(second, "second-still-live.txt"); });
    TEST_CHECK(!hasEntry(first, "second-still-live.txt"));
  }

  void testAutomountPatchAndRetry(Pump& pump) {
    Fixture fixture;
    fixture.write("target.txt", "one");

    auto mounted = std::make_shared<std::atomic<bool>>(true);
    std::vector<std::chrono::steady_clock::time_point> attempts;
    int failures = 0;
    std::size_t deferOnFailure = 0;
    bool failUnsupported = false;
    int probes = 0;

    DirectorySession session;
    session.setProbePolicy({
        .networkCheck = [](const std::string&) { return true; },
        .minInterval = 20ms,
        .maxInterval = 40ms,
        .skipLocalMonitor = true,
        .forceAutomount = true,
        .automountMountedCheck = [mounted] { return mounted->load(); },
        .backgroundScanErrorOverride = [&] -> std::optional<luciole::FileError> {
          if (failUnsupported) {
            return luciole::FileError{luciole::FileErrorKind::Unsupported, "tree limit reached"};
          }
          if (failures > 0) {
            --failures;
            attempts.push_back(std::chrono::steady_clock::now());
            if (attempts.size() == deferOnFailure) {
              session.setUpdatesDeferred(true);
            }
            return luciole::FileError{luciole::FileErrorKind::Unavailable, "transient network stall"};
          }
          return std::nullopt;
        },
        .onProbe = [&probes] { ++probes; },
    });
    session.open(fixture.location());
    ready(pump, session);
    session.setPollingActive(true);
    pump.until([&] { return probes >= 1; });

    // A child refresh that finds an unmounted folder must resume polling.
    mounted->store(false);
    session.revalidateChildren({"target.txt"}, true);
    const int probesDuringUnmountedPatch = probes;
    pump.until([&] { return probes >= probesDuringUnmountedPatch + 2; });
    fixture.write("target.txt", "updated-content");
    fixture.write("after-patch.txt", "ok");
    mounted->store(true);
    pump.until([&] { return hasEntry(session, "after-patch.txt") && entry(session, "target.txt").size == 15; });

    // Successful stat probes between failed reads must not reset the retry delay.
    failures = 3;
    fixture.write("after-transient.txt", "recovered");
    pump.until([&] { return !attempts.empty(); });
    TEST_CHECK(session.snapshot().status == DirectoryStatus::Ready && !session.snapshot().error);
    TEST_CHECK(hasEntry(session, "after-patch.txt"));
    pump.until([&] { return hasEntry(session, "after-transient.txt"); });

    TEST_CHECK(attempts.size() == 3);
    TEST_CHECK(attempts[2] - attempts[1] >= 100ms); // Second retry waits three 40 ms intervals.

    // A retry that fails while updates are deferred keeps the listing and runs again once they resume.
    attempts.clear();
    deferOnFailure = 2;
    failures = 2;
    fixture.write("after-deferral.txt", "recovered");
    pump.until([&] { return attempts.size() == 2; });
    TEST_CHECK(session.snapshot().status == DirectoryStatus::Ready && hasEntry(session, "after-transient.txt"));
    session.setUpdatesDeferred(false);
    pump.until([&] { return hasEntry(session, "after-deferral.txt"); });

    failUnsupported = true;
    fixture.write("triggers-unsupported.txt", "limit");
    pump.until([&] { return session.snapshot().status == DirectoryStatus::Error; });
    TEST_CHECK(session.snapshot().error && session.snapshot().error->kind == luciole::FileErrorKind::Unsupported);
  }

  // Rapid writes to one file in a large directory (> 512 entries) must patch the changed row in place
  // without running a full directory rescan in either eager or catalogue mode.
  void testLargeDirectorySingleFileEditPatchesInPlace(Pump& pump) {
    Fixture fixture;
    for (int i = 0; i < 640; ++i) {
      fixture.write(std::format("recording-{:04d}.mp4", i), "mp4");
    }
    fs::create_symlink(fixture.path / "recording-0001.mp4", fixture.path / "link.mp4");

    // Eager mode: a full rescan would re-run resolveLinks() and increment linkChecks past 1.
    {
      std::atomic<int> linkChecks{0};
      DirectorySession session(0, {}, [&](const std::string&) {
        linkChecks.fetch_add(1);
        return false;
      });
      session.open(fixture.location());
      ready(pump, session);
      pump.until([&] { return linkChecks.load() == 1; });
      TEST_CHECK(session.snapshot().entries.size() == 641);
      const auto recId = entry(session, "recording-0000.mp4").id;
      const auto peerId = entry(session, "recording-0639.mp4").id;
      TEST_CHECK(entry(session, "recording-0000.mp4").size == 3);

      bool droppedToLoading = false;
      session.setChangedCallback([&] {
        if (session.snapshot().status == DirectoryStatus::Loading) {
          droppedToLoading = true;
        }
      });

      for (int chunk = 0; chunk < 4; ++chunk) {
        std::ofstream out(fixture.path / "recording-0000.mp4", std::ios::binary | std::ios::app);
        out << "1234567890";
        out.flush();
        pump.once();
      }

      pump.until([&] { return entry(session, "recording-0000.mp4").size == 43; });
      const auto settleEnd = std::chrono::steady_clock::now() + 150ms;
      pump.until([&settleEnd] { return std::chrono::steady_clock::now() >= settleEnd; });
      TEST_CHECK(!droppedToLoading);
      TEST_CHECK(linkChecks.load() == 1);
      TEST_CHECK(entry(session, "recording-0000.mp4").id == recId);
      TEST_CHECK(entry(session, "recording-0639.mp4").id == peerId);
      session.setChangedCallback({});
    }

    // Catalogue mode: in-place patching refreshes facts inside the same BrowseCatalogue instance.
    {
      std::atomic<int> linkChecks{0};
      DirectorySession session(0, {}, [&](const std::string&) {
        linkChecks.fetch_add(1);
        return false;
      });
      session.setCatalogueEnabled(true);
      session.open(fixture.location());
      ready(pump, session);
      pump.until([&] { return linkChecks.load() == 1; });
      TEST_CHECK(session.snapshot().entries.isCatalogue());

      const auto& initial = session.snapshot().entries;
      std::size_t recIndex = initial.size();
      for (std::size_t i = 0; i < initial.size(); ++i) {
        if (initial.brief(i).name == "recording-0000.mp4") {
          recIndex = i;
          break;
        }
      }
      TEST_CHECK(recIndex < initial.size());
      session.requestMetadata(recIndex, initial.brief(recIndex).id);
      pump.until([&] {
        const auto* known = session.snapshot().entries.known(recIndex);
        return known != nullptr && known->size == 43;
      });

      const auto beforeEntries = session.snapshot().entries;
      {
        std::ofstream out(fixture.path / "recording-0000.mp4", std::ios::binary | std::ios::app);
        out << "1234567890";
        out.flush();
      }
      pump.until([&] {
        const auto* known = session.snapshot().entries.known(recIndex);
        return known != nullptr && known->size == 53;
      });
      const auto settleEnd = std::chrono::steady_clock::now() + 150ms;
      pump.until([&settleEnd] { return std::chrono::steady_clock::now() >= settleEnd; });
      TEST_CHECK(session.snapshot().entries.sameCatalogue(beforeEntries));
      TEST_CHECK(linkChecks.load() == 1);
    }
  }

  // Multiple staggered writers in a large directory must not starve in-place updates by pushing out the timer.
  void testLargeDirectoryConcurrentWritesDoNotStarve(Pump& pump) {
    Fixture fixture;
    for (int i = 0; i < 640; ++i) {
      fixture.write(std::format("recording-{:04d}.mp4", i), "mp4");
    }
    fs::create_symlink(fixture.path / "recording-0003.mp4", fixture.path / "link.mp4");

    std::atomic<int> linkChecks{0};
    DirectorySession session(0, {}, [&](const std::string&) {
      linkChecks.fetch_add(1);
      return false;
    });
    session.open(fixture.location());
    ready(pump, session);
    pump.until([&] { return linkChecks.load() == 1; });

    std::array<std::uint64_t, 3> observedSizes{3, 3, 3};
    int updatesDuringBurst = 0;
    session.setChangedCallback([&] {
      bool advanced = false;
      for (std::size_t w = 0; w < 3; ++w) {
        const auto name = std::format("recording-{:04d}.mp4", w);
        const auto size = entry(session, name).size.value_or(0);
        if (size > observedSizes[w]) {
          observedSizes[w] = size;
          advanced = true;
        }
      }
      if (advanced) {
        ++updatesDuringBurst;
      }
    });

    // Write every 80 ms across 3 files for ~1.44 s (faster than the 400 ms coalesce window).
    constexpr int kTotalWrites = 18;
    for (int step = 0; step < kTotalWrites; ++step) {
      const auto name = std::format("recording-{:04d}.mp4", step % 3);
      std::ofstream out(fixture.path / name, std::ios::binary | std::ios::app);
      out << "1234567890";
      out.flush();
      const auto nextStep = std::chrono::steady_clock::now() + 80ms;
      while (std::chrono::steady_clock::now() < nextStep) {
        pump.once();
      }
    }

    TEST_CHECK(updatesDuringBurst >= 2);
    const std::uint64_t finalSize = 3 + static_cast<std::uint64_t>(kTotalWrites / 3) * 10;
    pump.until([&] {
      return entry(session, "recording-0000.mp4").size == finalSize
          && entry(session, "recording-0001.mp4").size == finalSize
          && entry(session, "recording-0002.mp4").size == finalSize;
    });
    TEST_CHECK(linkChecks.load() == 1);
    session.setChangedCallback({});
  }
} // namespace

int main() {
  try {
    // A private home with configured user folders, selected before GLib first reads either.
    const Fixture profile;
    fs::create_directories(profile.path / "home");
    fs::create_directories(profile.path / "config");
    {
      std::ofstream dirs(profile.path / "config/user-dirs.dirs");
      dirs
          << "XDG_DESKTOP_DIR=\"$HOME/Desktop\"\nXDG_DOCUMENTS_DIR=\"$HOME/Docs\"\nXDG_MUSIC_DIR=\"$HOME/\"\n"
          << "XDG_PICTURES_DIR=\""
          << (profile.path / "home/Pictures").native()
          << "\"\n";
    }
    g_setenv("HOME", (profile.path / "home").c_str(), TRUE);
    g_setenv("XDG_CONFIG_HOME", (profile.path / "config").c_str(), TRUE);
    testLocations();
    Pump pump;
    testLocalIconsAndLocations(pump, profile.path);
    testContentTypes(pump);
    testCustomIcons(pump, false);
    testCustomIcons(pump, true);
    testIconPassSlices(pump);
    testIconsDropWithFolder(pump);
    testEnumerationAndMonitoring(pump);
    testSearchSnapshotOwnership(pump);
    testGenerationAndLifetime(pump);
    testChangesDuringLoading(pump);
    testSilentMonitorRescans(pump);
    testLateAdditionNotifications(pump, true);
    testLateAdditionNotifications(pump, false);
    testErrorsAndEmpty(pump);
    testChurnDoesNotStarve(pump);
    testMetadataAbsenceAndTypes();
    testCapabilityLifecycle(pump);
    testNativeMatchesGio(pump);
    testNativeUnsupportedFallsBack(pump);
    testNetworkFilesystem();
    testFocusedStampPollingAndIdentityPreservation(pump);
    testVisiblePollingDeferralAndInPlaceEdits(pump);
    testUnstampedFallbackEnumeration(pump);
    testMultiViewportChildRotation(pump);
    testCatalogueForcedFactDeferral(pump);
    testSymlinkSilentRevalidation(pump);
    testGvfsProviderUnstampedFallback(pump);
    testUnstampedLargeDirectoryDeletion(pump);
    testProviderStaticStampReconciliation(pump);
    testUnpolledReadRecovery(pump, true);
    testUnpolledReadRecovery(pump, false);
    testAutomountRecoveryAndVisibilityRemount(pump);
    testAutomountPatchAndRetry(pump);
    testSlowLinkTarget(pump);
    testLateLinkPassIsDropped(pump);
    testDeferredSniffing(pump);
    testBrowseCatalogue(pump);
    testCatalogueContinuity();
    testLargeDirectorySingleFileEditPatchesInPlace(pump);
    testLargeDirectoryConcurrentWritesDoNotStarve(pump);
    testMediaFacts(pump);
    for (const auto* part : {"rescan", "retry", "stop", "edit"}) {
      testMediaFactsLifecycle(pump, part);
    }
    testPendingMediaReplacement(pump);
    testMediaFactsUnderChurn(pump);
    testMediaPublicationCoalescing(pump);
    std::println("directory session checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "directory session test: {}", error.what());
    return 1;
  }
}
