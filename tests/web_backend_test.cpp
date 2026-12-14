#include "systemshare_test_runtime.h"

#include <emscripten.h>

#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <string>

namespace {

using namespace huxerui;
using namespace huxerui::systemshare;
using namespace huxerui::systemshare::testing;

int g_failures = 0;

void Expect(bool condition, const char* expr, int line) {
  if (!condition) {
    std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
    ++g_failures;
  }
}

#define EXPECT(expr) Expect(static_cast<bool>(expr), #expr, __LINE__)

EM_JS(void, InstallWebShareHarness, (int mode), {
  if (typeof globalThis.File !== "function") {
    globalThis.File = class PolyfillFile {
      constructor(parts, name, options) {
        this.name = String(name);
        this.type = (options && options.type) ? String(options.type) : "";
        let total = 0;
        const chunks = [];
        for (const part of parts || []) {
          const arr = part instanceof Uint8Array ? part : new Uint8Array(part);
          chunks.push(arr);
          total += arr.byteLength;
        }
        this._bytes = new Uint8Array(total);
        let offset = 0;
        for (const chunk of chunks) {
          this._bytes.set(chunk, offset);
          offset += chunk.byteLength;
        }
        this.size = total;
      }
      async arrayBuffer() { return this._bytes.buffer; }
    };
  }

  globalThis.__lastSharePayload = null;
  const setProp = (obj, key, val) => {
    Object.defineProperty(obj, key, { value: val, configurable: true, writable: true });
  };
  const win = typeof globalThis.window === "object" && globalThis.window ? globalThis.window : {};
  setProp(globalThis, "window", win);

  const nav = {};
  if (mode === 0) {
    setProp(win, "isSecureContext", true);
  } else if (mode === 1) {
    setProp(win, "isSecureContext", false);
    nav.share = async () => {};
  } else if (mode === 2) {
    setProp(win, "isSecureContext", true);
    nav.share = async (data) => {
      globalThis.__lastSharePayload = data;
    };
  } else if (mode === 3) {
    setProp(win, "isSecureContext", true);
    nav.canShare = (data) => {
      if (data && Array.isArray(data.files)) {
        for (const f of data.files) {
          if (f.name && f.name.endsWith(".exe")) return false;
        }
      }
      return true;
    };
    nav.share = async (data) => {
      globalThis.__lastSharePayload = data;
    };
  } else {
    setProp(win, "isSecureContext", true);
    nav.canShare = () => true;
    nav.share = async () => {
      const names = {
        4: "AbortError",
        5: "NotAllowedError",
        6: "InvalidStateError",
        7: "TypeError",
        8: "DataError",
      };
      const err = new Error("Simulated " + names[mode]);
      err.name = names[mode];
      throw err;
    };
  }
  setProp(globalThis, "navigator", nav);
});

EM_JS(int, VerifyLastWebFilePayload, (const char* expected_name, const char* expected_mime,
                                      const char* expected_text), {
  const payload = globalThis.__lastSharePayload;
  if (!payload || !Array.isArray(payload.files) || payload.files.length !== 1) return 0;
  const f = payload.files[0];
  if (f.name !== UTF8ToString(expected_name)) return 0;
  if (f.type !== UTF8ToString(expected_mime)) return 0;
  const want = UTF8ToString(expected_text);
  const actual = new TextDecoder().decode(f._bytes || new Uint8Array());
  return actual === want ? 1 : 0;
});

EM_JS(void, ScheduleWebPump, (), {
  setTimeout(() => {
    Module._huxeruiSystemShareWebTestPump();
  }, 0);
});

class WebTestRuntime final : public huxerui::Runtime {
public:
  WebTestRuntime()
      : Runtime([this](std::function<void()> callback) {
          pending_.push_back(std::move(callback));
          if (!scheduled_) {
            scheduled_ = true;
            ScheduleWebPump();
          }
        }),
        application_(EmptyRoot,
                     AppOptions{
                         .quit_on_last_window_closed = false,
                         .application_hooks = {
                             systemshare::Install,
                             [this](ApplicationContext&) {
                               app_handle_.emplace(UseApplication());
                               app_tasks_ = UseApplicationTaskScope();
                               service_ = UseService<ShareService>();
                             },
                         },
                     }) {
    InitializeApplication(application_, LaunchActivation{}, ApplicationLifecycleState::Active);
  }

  ~WebTestRuntime() override { Retire(); }

  const std::shared_ptr<ShareService>& Service() const noexcept { return service_; }
  TaskScope Tasks() const noexcept { return app_tasks_; }

  WindowHandle OpenTestWindow() {
    Check(app_handle_.has_value(), "ApplicationHandle not captured");
    return app_handle_->OpenWindow(EmptyRoot, {.title = "WebTest"});
  }

  void Pump() {
    scheduled_ = false;
    while (!pending_.empty()) {
      auto cb = std::move(pending_.front());
      pending_.pop_front();
      cb();
    }
  }

private:
  bool SupportsMultipleWindows() const noexcept override { return true; }

  std::unique_ptr<UiWindow> CreateUiWindow(ViewFactory content,
                                           const WindowOptions& options) override {
    return std::make_unique<TestUiWindow>(*this, std::move(content), options);
  }

  void OnRuntimeStopped() override {}

  std::deque<std::function<void()>> pending_;
  bool scheduled_ = false;
  Application application_;
  std::optional<ApplicationHandle> app_handle_;
  TaskScope app_tasks_;
  std::shared_ptr<ShareService> service_;
};

std::unique_ptr<WebTestRuntime> g_web_runtime;

Task<void> RunWebTestsAsync(std::shared_ptr<ShareService> share, WindowHandle window) {

  InstallWebShareHarness(0);
  {
    auto caps = co_await share->QueryCapabilitiesAsync();
    EXPECT(caps.Succeeded());
    EXPECT(!caps->can_share);
    auto can = co_await share->CanShareAsync(ShareContent{.text = "hi"});
    EXPECT(can.Succeeded());
    EXPECT(can.Value() == false);
    auto res = co_await share->ShareAsync(window, ShareContent{.text = "hi"});
    EXPECT(!res.Succeeded());
    EXPECT(res.Error().code == ShareErrorCode::Unsupported);
  }

  InstallWebShareHarness(1);
  {
    auto caps = co_await share->QueryCapabilitiesAsync();
    EXPECT(caps.Succeeded());
    EXPECT(!caps->can_share);
  }

  InstallWebShareHarness(2);
  {
    auto caps = co_await share->QueryCapabilitiesAsync();
    EXPECT(caps.Succeeded());
    EXPECT(caps->can_share);
    EXPECT(caps->supports_text);
    EXPECT(caps->supports_url);
    EXPECT(!caps->supports_files);
    EXPECT(caps->requires_user_activation);
    EXPECT(caps->reports_completion);
    EXPECT(!caps->supports_anchor_rect);

    auto res = co_await share->ShareAsync(
        window, ShareContent{.title = "T", .text = "Body", .url = Uri("https://huxerui.dev")});
    EXPECT(res.Succeeded());
    EXPECT(res->status == ShareStatus::Completed);
  }

  InstallWebShareHarness(3);
  {
    auto caps = co_await share->QueryCapabilitiesAsync();
    EXPECT(caps.Succeeded());
    EXPECT(caps->supports_files);
    EXPECT(caps->supports_multiple_files);
    EXPECT(caps->supports_mixed_content);

    Bytes payload{std::byte{'h'}, std::byte{'i'}, std::byte{'!'}};
    auto allowed = co_await share->CanShareAsync(
        ShareContent{.attachments = {ShareAttachment::FromBytes(payload, "note.txt", "text/plain")}});
    EXPECT(allowed.Succeeded() && allowed.Value() == true);

    auto blocked = co_await share->CanShareAsync(
        ShareContent{.attachments = {ShareAttachment::FromBytes(payload, "run.exe")}});
    EXPECT(blocked.Succeeded() && blocked.Value() == false);

    auto res = co_await share->ShareAsync(
        window,
        ShareContent{
            .title = "Note",
            .attachments = {ShareAttachment::FromBytes(payload, "note.txt", "text/plain")},
        });
    EXPECT(res.Succeeded());
    EXPECT(res->status == ShareStatus::Completed);
    EXPECT(VerifyLastWebFilePayload("note.txt", "text/plain", "hi!") == 1);
  }

  InstallWebShareHarness(4);
  {
    auto res = co_await share->ShareAsync(window, ShareContent{.text = "abort"});
    EXPECT(res.Succeeded());
    EXPECT(res->status == ShareStatus::Dismissed);
  }
  InstallWebShareHarness(5);
  {
    auto res = co_await share->ShareAsync(window, ShareContent{.text = "gesture"});
    EXPECT(!res.Succeeded());
    EXPECT(res.Error().code == ShareErrorCode::UserActivationRequired);
  }
  InstallWebShareHarness(6);
  {
    auto res = co_await share->ShareAsync(window, ShareContent{.text = "busy"});
    EXPECT(!res.Succeeded());
    EXPECT(res.Error().code == ShareErrorCode::Busy);
  }
  InstallWebShareHarness(7);
  {
    auto res = co_await share->ShareAsync(window, ShareContent{.text = "type"});
    EXPECT(!res.Succeeded());
    EXPECT(res.Error().code == ShareErrorCode::Unsupported);
  }
  InstallWebShareHarness(8);
  {
    auto res = co_await share->ShareAsync(window, ShareContent{.text = "data"});
    EXPECT(!res.Succeeded());
    EXPECT(res.Error().code == ShareErrorCode::InvalidContent);
  }

  if (g_failures != 0) {
    std::cerr << g_failures << " Web backend test assertion(s) failed.\n";
    emscripten_force_exit(EXIT_FAILURE);
  }
  std::cout << "All Lib-SystemShare Web backend tests passed.\n";
  emscripten_force_exit(EXIT_SUCCESS);
}

} // namespace

extern "C" {
EMSCRIPTEN_KEEPALIVE
void huxeruiSystemShareWebTestPump() {
  if (g_web_runtime) {
    g_web_runtime->Pump();
  }
}
} // extern "C"

int main() {
  g_web_runtime = std::make_unique<WebTestRuntime>();
  auto share = g_web_runtime->Service();
  auto window = g_web_runtime->OpenTestWindow();
  auto scope = g_web_runtime->Tasks();
  scope.Launch([share, window]() -> Task<void> {
    co_await RunWebTestsAsync(share, window);
  });
  g_web_runtime->Pump();
  emscripten_exit_with_live_runtime();
  return 0;
}
