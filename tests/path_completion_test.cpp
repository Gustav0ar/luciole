#include "browser/path_completion.h"
#include "fs/file_query.h"
#include "fs/gio_interop.h"
#include "test_check.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <optional>
#include <print>
#include <thread>
#include <utility>

namespace {
  using namespace luciole;
  enum class Step : std::uint8_t { Open, Read, Close };
  struct Pending {
    Step step;
    GioPtr<GTask> task;
    int count = 0;
  };
  struct Provider {
    std::thread::id main = std::this_thread::get_id();
    std::deque<Pending> pending;
    std::vector<ChildInfo> entries;
    unsigned files = 0, enumerators = 0, opens = 0, reads = 0, closes = 0;
    Provider();
    ~Provider();
    void checkThread() const { TEST_CHECK(std::this_thread::get_id() == main); }
    Location root() const { return Location::fromUri("completion-test:///root/"); }
    void request(GObject*, Step, GCancellable*, GAsyncReadyCallback, gpointer, int count = 0);
    void reply(std::optional<GIOErrorEnum> failure = std::nullopt);
  };
  struct TestFile {
    GObject parent;
    Provider* provider;
    char* uri;
  };
  struct TestFileClass {
    GObjectClass parent;
  };
  struct TestEnumerator {
    GFileEnumerator parent;
    Provider* provider;
    std::size_t offset;
  };
  struct TestEnumeratorClass {
    GFileEnumeratorClass parent;
  };
  void fileInterface(GFileIface* iface);
  // GObject's generated entry-point names are part of its C API.
  // NOLINTBEGIN(readability-identifier-naming)
  G_DEFINE_TYPE_WITH_CODE(TestFile, test_file, G_TYPE_OBJECT, G_IMPLEMENT_INTERFACE(G_TYPE_FILE, fileInterface))
  G_DEFINE_TYPE(TestEnumerator, test_enumerator, G_TYPE_FILE_ENUMERATOR)
  void test_file_init(TestFile*) {}
  void test_file_class_init(TestFileClass* klass) {
    G_OBJECT_CLASS(klass)->finalize = +[](GObject* object) {
      auto& file = *reinterpret_cast<TestFile*>(object);
      file.provider->checkThread();
      --file.provider->files;
      g_free(file.uri);
      G_OBJECT_CLASS(test_file_parent_class)->finalize(object);
    };
  }
  void test_enumerator_init(TestEnumerator*) {}
  void test_enumerator_class_init(TestEnumeratorClass* klass) {
    G_OBJECT_CLASS(klass)->finalize = +[](GObject* object) {
      auto& enumerator = *reinterpret_cast<TestEnumerator*>(object);
      enumerator.provider->checkThread();
      --enumerator.provider->enumerators;
      G_OBJECT_CLASS(test_enumerator_parent_class)->finalize(object);
    };
    auto& iface = *G_FILE_ENUMERATOR_CLASS(klass);
    iface.next_files_async =
        +[](GFileEnumerator* source, int count, int, GCancellable* token, GAsyncReadyCallback callback, gpointer data) {
          reinterpret_cast<TestEnumerator*>(source)->provider->request(
              G_OBJECT(source), Step::Read, token, callback, data, count
          );
        };
    iface.next_files_finish = +[](GFileEnumerator*, GAsyncResult* result, GError** error) {
      return static_cast<GList*>(g_task_propagate_pointer(G_TASK(result), error));
    };
    iface.close_async =
        +[](GFileEnumerator* source, int, GCancellable* token, GAsyncReadyCallback callback, gpointer data) {
          // Cleanup must be allowed after the enumeration's cancellation.
          TEST_CHECK(token == nullptr);
          reinterpret_cast<TestEnumerator*>(source)->provider->request(
              G_OBJECT(source), Step::Close, token, callback, data
          );
        };
    iface.close_finish = +[](GFileEnumerator*, GAsyncResult* result, GError** error) {
      return g_task_propagate_boolean(G_TASK(result), error);
    };
  }
  // NOLINTEND(readability-identifier-naming)
  GFile* lookup(GVfs*, const char* uri, gpointer data) {
    auto& provider = *static_cast<Provider*>(data);
    provider.checkThread();
    auto* file = reinterpret_cast<TestFile*>(g_object_new(test_file_get_type(), nullptr));
    file->provider = &provider;
    std::string canonical = uri;
    if (canonical.ends_with('/') && canonical != "completion-test:///root/") {
      canonical.pop_back();
    }
    file->uri = g_strdup(canonical.c_str());
    ++provider.files;
    return G_FILE(file);
  }
  void fileInterface(GFileIface* iface) {
    iface->get_uri = +[](GFile* file) { return g_strdup(reinterpret_cast<TestFile*>(file)->uri); };
    iface->get_uri_scheme = +[](GFile*) { return g_strdup("completion-test"); };
    iface->has_uri_scheme =
        +[](GFile*, const char* scheme) -> gboolean { return g_str_equal(scheme, "completion-test"); };
    iface->is_native = +[](GFile*) -> gboolean { return FALSE; };
    iface->get_path = +[](GFile*) -> char* {
      // Provider completion must not invoke GVfs's potentially blocking native-path lookup.
      TEST_CHECK(false);
      return nullptr;
    };
    iface->resolve_relative_path = +[](GFile* source, const char* name) {
      const auto& file = *reinterpret_cast<TestFile*>(source);
      const luciole::GString escaped(g_uri_escape_string(name, "/", FALSE));
      const std::string uri = std::string(file.uri) + escaped.get();
      return lookup(nullptr, uri.c_str(), file.provider);
    };
    iface->enumerate_children_async = +[](GFile* file, const char*, GFileQueryInfoFlags, int, GCancellable* token,
                                          GAsyncReadyCallback callback, gpointer data) {
      reinterpret_cast<TestFile*>(file)->provider->request(G_OBJECT(file), Step::Open, token, callback, data);
    };
    iface->enumerate_children_finish = +[](GFile*, GAsyncResult* result, GError** error) {
      return static_cast<GFileEnumerator*>(g_task_propagate_pointer(G_TASK(result), error));
    };
  }
  Provider::Provider() {
    entries = {
        {.name = "Zebra", .displayName = "Zebra", .type = FileType::Directory},
        {.name = "Alpha space café", .displayName = "Alpha space café", .type = FileType::Directory},
        {.name = ".hidden", .displayName = ".hidden", .type = FileType::Directory, .hidden = true},
        {.name = "file.txt", .displayName = "file.txt", .type = FileType::Regular},
        {.name = "raw-" + std::string(1, static_cast<char>(0xff)),
         .displayName = "raw name",
         .type = FileType::Directory},
    };
    TEST_CHECK(g_vfs_register_uri_scheme(
        g_vfs_get_default(), "completion-test", lookup, this, nullptr, nullptr, nullptr, nullptr
    ));
  }
  Provider::~Provider() {
    checkThread();
    TEST_CHECK(pending.empty() && files == 0 && enumerators == 0);
    TEST_CHECK(g_vfs_unregister_uri_scheme(g_vfs_get_default(), "completion-test"));
  }
  void Provider::request(
      GObject* source, Step step, GCancellable* token, GAsyncReadyCallback callback, gpointer data, int count
  ) {
    checkThread();
    GioPtr<GTask> task(g_task_new(source, token, callback, data));
    // Force late success delivery to test the consumer's own obsolete-request and cancellation gates.
    g_task_set_check_cancellable(task.get(), FALSE);
    pending.push_back({step, std::move(task), count});
    switch (step) {
    case Step::Open:
      ++opens;
      break;
    case Step::Read:
      ++reads;
      TEST_CHECK(count > 0 && count <= 64);
      break;
    case Step::Close:
      ++closes;
      break;
    }
  }
  void freeInfos(gpointer pointer) { g_list_free_full(static_cast<GList*>(pointer), g_object_unref); }
  void Provider::reply(std::optional<GIOErrorEnum> failure) {
    checkThread();
    TEST_CHECK(!pending.empty());
    auto next = std::move(pending.front());
    pending.pop_front();
    if (failure) {
      g_task_return_new_error(next.task.get(), G_IO_ERROR, *failure, "Fixture enumeration error");
    } else if (next.step == Step::Open) {
      auto* enumerator = reinterpret_cast<TestEnumerator*>(
          g_object_new(test_enumerator_get_type(), "container", g_task_get_source_object(next.task.get()), nullptr)
      );
      enumerator->provider = this;
      ++enumerators;
      g_task_return_pointer(next.task.get(), enumerator, g_object_unref);
    } else if (next.step == Step::Read) {
      auto& enumerator = *reinterpret_cast<TestEnumerator*>(g_task_get_source_object(next.task.get()));
      GList* list = nullptr;
      for (int i = 0; i < next.count && enumerator.offset < entries.size(); ++i) {
        const auto& entry = entries[enumerator.offset++];
        auto* info = g_file_info_new();
        g_file_info_set_name(info, entry.name.c_str());
        g_file_info_set_display_name(info, entry.displayName.c_str());
        g_file_info_set_file_type(
            info, entry.type == FileType::Directory ? G_FILE_TYPE_DIRECTORY : G_FILE_TYPE_REGULAR
        );
        g_file_info_set_is_hidden(info, entry.hidden);
        list = g_list_prepend(list, info);
      }
      g_task_return_pointer(next.task.get(), g_list_reverse(list), freeInfos);
    } else {
      g_task_return_boolean(next.task.get(), TRUE);
    }
  }
  void pump(const std::function<bool()>& ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready()) {
      TEST_CHECK(std::chrono::steady_clock::now() < deadline);
      (void)g_main_context_iteration(nullptr, FALSE);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    while (g_main_context_iteration(nullptr, FALSE)) {
    }
  }
  void step(Provider& provider, Step expected, std::optional<GIOErrorEnum> failure = std::nullopt) {
    pump([&] { return !provider.pending.empty(); });
    TEST_CHECK(provider.pending.front().step == expected);
    provider.reply(failure);
    while (g_main_context_iteration(nullptr, FALSE)) {
    }
  }
  void finish(Provider& provider, const std::function<bool()>& done) {
    while (!done()) {
      pump([&] { return done() || !provider.pending.empty(); });
      if (!done()) {
        provider.reply();
        while (g_main_context_iteration(nullptr, FALSE)) {
        }
      }
    }
    pump([&] { return provider.pending.empty() && provider.files == 0 && provider.enumerators == 0; });
  }
  void providerChecks() {
    Provider provider;
    PathCompletion completion;
    const auto root = provider.root();
    PathSuggestions result;
    bool done = false;
    const auto receive = [&](PathSuggestions value) {
      result = std::move(value);
      done = true;
    };
    completion.children(root, false, receive);
    TEST_CHECK(!done && provider.opens == 1);
    step(provider, Step::Open);
    step(provider, Step::Read);
    step(provider, Step::Read);
    TEST_CHECK(!done && provider.closes == 1);
    step(provider, Step::Close);
    finish(provider, [&] { return done; });
    TEST_CHECK(result.error.empty() && !result.truncated && result.items.size() == 3);
    TEST_CHECK(result.items.front().label == "Alpha space café");
    TEST_CHECK(result.items.front().text == "completion-test:///root/Alpha%20space%20caf%C3%A9/");
    TEST_CHECK(std::ranges::any_of(result.items, [](const auto& item) { return item.text.contains("%FF"); }));
    for (const auto& item : result.items) {
      TEST_CHECK(resolveLocationText(item.text, root) == item.location);
    }
    done = false;
    completion.complete(root.uri() + ".", root, false, receive);
    finish(provider, [&] { return done; });
    TEST_CHECK(result.items.size() == 1 && result.items.front().label == ".hidden");
    done = false;
    completion.children(root, false, receive);
    step(provider, Step::Open, G_IO_ERROR_NOT_MOUNTED);
    finish(provider, [&] { return done; });
    TEST_CHECK(!result.error.empty() && result.items.empty());
    done = false;
    completion.children(root, false, receive);
    step(provider, Step::Open);
    step(provider, Step::Read, G_IO_ERROR_PERMISSION_DENIED);
    TEST_CHECK(!done);
    step(provider, Step::Close);
    finish(provider, [&] { return done; });
    TEST_CHECK(!result.error.empty());
    done = false;
    completion.children(root, false, receive);
    step(provider, Step::Open);
    step(provider, Step::Read);
    step(provider, Step::Read);
    step(provider, Step::Close, G_IO_ERROR_FAILED);
    finish(provider, [&] { return done; });
    TEST_CHECK(!result.error.empty());
    provider.entries.clear();
    for (int i = 0; i < 270; ++i) {
      provider.entries.push_back(
          {.name = "folder-" + std::to_string(i), .displayName = "folder", .type = FileType::Directory}
      );
    }
    const auto before = provider.reads;
    done = false;
    completion.children(root, true, receive);
    finish(provider, [&] { return done; });
    TEST_CHECK(result.truncated && result.items.size() == 256 && provider.reads - before == 5);
  }
  void cancellationChecks() {
    for (const auto stage : {Step::Open, Step::Read, Step::Close}) {
      for (const bool destroy : {false, true}) {
        Provider provider;
        auto completion = std::make_unique<PathCompletion>();
        bool delivered = false;
        completion->children(provider.root(), true, [&](const auto&) { delivered = true; });
        if (stage != Step::Open) {
          step(provider, Step::Open);
        }
        if (stage == Step::Close) {
          step(provider, Step::Read);
          step(provider, Step::Read);
        }
        if (destroy) {
          completion.reset();
        } else {
          completion->cancel();
        }
        bool current = false;
        PathCompletion another;
        another.children(provider.root(), false, [&](const auto& result) {
          TEST_CHECK(result.error.empty());
          current = true;
        });
        finish(provider, [&] { return current && provider.pending.empty(); });
        TEST_CHECK(!delivered && provider.closes == 2);
      }
    }
    Provider provider;
    PathCompletion completion;
    bool obsolete = false, current = false;
    completion.children(provider.root(), true, [&](const auto&) { obsolete = true; });
    completion.complete(provider.root().uri() + "Z", provider.root(), false, [&](const auto& result) {
      TEST_CHECK(result.error.empty() && result.items.size() == 1 && result.items.front().label == "Zebra");
      current = true;
    });
    finish(provider, [&] { return current && provider.pending.empty(); });
    TEST_CHECK(!obsolete);
  }
  void providerStress(const std::string& uri) {
    const auto root = Location::fromUri(uri);
    const auto native = Location::fromPath("/tmp");
    for (unsigned round = 0; round < 40; ++round) {
      std::vector<std::unique_ptr<PathCompletion>> completions;
      unsigned completed = 0;
      for (unsigned i = 0; i < 8; ++i) {
        auto completion = std::make_unique<PathCompletion>();
        for (const auto* text : {"d", "da", "dav:", "dav:/", "dav://", "dav://1", "dav://127."}) {
          completion->complete(text, root, false, [](const auto&) {});
        }
        completion->complete(uri + "/A", native, false, [](const auto&) {});
        completion->children(root, false, [&](const auto& result) {
          TEST_CHECK(result.error.empty() && !result.items.empty());
          for (const auto& item : result.items) {
            TEST_CHECK(item.text.starts_with("dav:") && item.text.ends_with('/'));
            TEST_CHECK(resolveLocationText(item.text, native) == item.location);
          }
          ++completed;
        });
        completions.push_back(std::move(completion));
      }
      pump([&] { return completed == completions.size(); });
    }
    std::println("Real provider completion stress passed (320 requests after rapid replacements)");
  }
} // namespace

int main(int argc, char** argv) {
  if (argc == 3 && std::string_view(argv[1]) == "--provider") {
    providerStress(argv[2]);
    return 0;
  }
  TEST_CHECK(argc == 1);
  providerChecks();
  cancellationChecks();
  std::println("Asynchronous provider completion checks passed");
}
