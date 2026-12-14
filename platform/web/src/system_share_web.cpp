#include "../../../src/system_share_internal.h"

#include <emscripten.h>
#include <emscripten/val.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

namespace huxerui::systemshare::detail {
namespace {

using Outcome = ShareResult<ShareOutcome>;

struct PendingWebShare {
  CallbackCompletion<Outcome> completion;
};

std::unordered_map<std::uint32_t, PendingWebShare> g_pending_shares;
std::uint32_t g_next_share_id = 1;

enum WebShareResultCode : int {
  kWebCompleted = 0,
  kWebDismissed = 1,
  kWebUserActivationRequired = 2,
  kWebBusy = 3,
  kWebUnsupported = 4,
  kWebInvalidContent = 5,
  kWebPlatformFailure = 6,
};

extern "C" {
EMSCRIPTEN_KEEPALIVE
void huxeruiSystemShareWebResolve(std::uint32_t id, int code, const char* message) {
  const auto it = g_pending_shares.find(id);
  if (it == g_pending_shares.end()) return;
  auto completion = std::move(it->second.completion);
  g_pending_shares.erase(it);

  const std::string detail_msg = message ? std::string(message) : std::string{};
  switch (code) {
    case kWebCompleted:
      completion.Complete(Outcome::Success(
          ShareOutcome{.status = ShareStatus::Completed, .target_id = std::nullopt}));
      break;
    case kWebDismissed:
      completion.Complete(Outcome::Success(
          ShareOutcome{.status = ShareStatus::Dismissed, .target_id = std::nullopt}));
      break;
    case kWebUserActivationRequired:
      completion.Complete(Failure<ShareOutcome>(
          ShareErrorCode::UserActivationRequired,
          detail_msg.empty() ? "Web Share requires an active user gesture" : detail_msg));
      break;
    case kWebBusy:
      completion.Complete(Failure<ShareOutcome>(
          ShareErrorCode::Busy,
          detail_msg.empty() ? "A Web Share operation is already in progress" : detail_msg));
      break;
    case kWebUnsupported:
      completion.Complete(Failure<ShareOutcome>(
          ShareErrorCode::Unsupported,
          detail_msg.empty() ? "The browser does not support sharing this content" : detail_msg));
      break;
    case kWebInvalidContent:
      completion.Complete(Failure<ShareOutcome>(
          ShareErrorCode::InvalidContent,
          detail_msg.empty() ? "Invalid Web Share payload" : detail_msg));
      break;
    default:
      completion.Complete(Failure<ShareOutcome>(
          ShareErrorCode::PlatformFailure,
          detail_msg.empty() ? "Web Share failed" : detail_msg));
      break;
  }
}
} // extern "C"

EM_JS(int, QueryWebShareCapabilityMask, (), {
  if (typeof navigator === "undefined" || typeof navigator.share !== "function") {
    return 0;
  }
  if (typeof window !== "undefined" && window.isSecureContext === false) {
    return 0;
  }
  let mask = 1; // bit 0: can_share (text & url)
  if (typeof navigator.canShare === "function" && typeof File === "function") {
    try {
      const f1 = new File([new Uint8Array([0x20])], "probe1.txt", { type: "text/plain" });
      const f2 = new File([new Uint8Array([0x20])], "probe2.txt", { type: "text/plain" });
      if (navigator.canShare({ files: [f1] })) {
        mask |= 2; // bit 1: supports_files
        if (navigator.canShare({ files: [f1, f2] })) {
          mask |= 4; // bit 2: supports_multiple_files
        }
        if (navigator.canShare({ text: "probe", files: [f1] })) {
          mask |= 8; // bit 3: supports_mixed_content
        }
      }
    } catch (_) {
    }
  }
  return mask;
});

EM_JS(void, InvokeWebSharePromise, (std::uint32_t id, emscripten::EM_VAL data_handle), {
  const shareData = Emval.toValue(data_handle);
  const report = (code, msg) => {
    const text = msg ? String(msg) : "";
    const len = lengthBytesUTF8(text) + 1;
    const ptr = _malloc(len);
    if (ptr) {
      stringToUTF8(text, ptr, len);
    }
    Module._huxeruiSystemShareWebResolve(id, code, ptr);
    if (ptr) {
      _free(ptr);
    }
  };
  try {
    Promise.resolve(navigator.share(shareData)).then(
      () => report(0, ""),
      (err) => {
        const name = err && err.name ? String(err.name) : "";
        const msg = err && err.message ? String(err.message) : name;
        if (name === "AbortError") {
          report(1, msg);
        } else if (name === "NotAllowedError") {
          report(2, msg);
        } else if (name === "InvalidStateError") {
          report(3, msg);
        } else if (name === "TypeError") {
          report(4, msg);
        } else if (name === "DataError") {
          report(5, msg);
        } else {
          report(6, msg);
        }
      }
    );
  } catch (err) {
    const name = err && err.name ? String(err.name) : "";
    const msg = err && err.message ? String(err.message) : name;
    if (name === "TypeError") {
      report(4, msg);
    } else if (name === "NotAllowedError") {
      report(2, msg);
    } else {
      report(6, msg);
    }
  }
});

ShareCapabilities QueryWebCapabilities() {
  ShareCapabilities caps;
  const int mask = QueryWebShareCapabilityMask();
  if ((mask & 1) == 0) {
    return caps;
  }
  caps.can_share = true;
  caps.supports_text = true;
  caps.supports_url = true;
  caps.supports_files = (mask & 2) != 0;
  caps.supports_multiple_files = (mask & 4) != 0;
  caps.supports_mixed_content = (mask & 8) != 0;
  caps.requires_user_activation = true;
  caps.reports_completion = true;
  caps.supports_anchor_rect = false;
  return caps;
}

emscripten::val MakeJsFile(const std::string& name, const std::string& mime,
                           const std::shared_ptr<const Bytes>& bytes) {
  const auto file_ctor = emscripten::val::global("File");
  const auto parts = emscripten::val::array();
  if (bytes && !bytes->empty()) {
    const auto view = emscripten::val(emscripten::typed_memory_view(
        bytes->size(), reinterpret_cast<const std::uint8_t*>(bytes->data())));
    const auto copied = emscripten::val::global("Uint8Array").new_(view);
    parts.call<void>("push", copied);
  }
  auto options = emscripten::val::object();
  options.set("type", mime);
  return file_ctor.new_(parts, name, options);
}

class WebShareBackend final : public Backend {
public:
  bool UsesFileStaging() const noexcept override { return false; }

  Task<ShareResult<ShareCapabilities>> QueryCapabilitiesAsync() const override {
    co_return ShareResult<ShareCapabilities>::Success(QueryWebCapabilities());
  }

  Task<ShareResult<bool>> CanShareAsync(const ValidatedContent& content) const override {
    const auto caps = QueryWebCapabilities();
    if (!CapabilitiesSupportContent(caps, content)) {
      co_return ShareResult<bool>::Success(false);
    }
    const auto navigator = emscripten::val::global("navigator");
    if (navigator["canShare"].isUndefined()) {
      co_return ShareResult<bool>::Success(content.attachments.empty());
    }

    auto data = emscripten::val::object();
    if (content.title) data.set("title", *content.title);
    if (content.text) data.set("text", *content.text);
    if (content.url) data.set("url", content.url->ToString());
    if (!content.attachments.empty()) {
      auto files = emscripten::val::array();
      const auto probe = std::make_shared<Bytes>(1, std::byte{0x20});
      for (const auto& item : content.attachments) {
        files.call<void>("push", MakeJsFile(item.file_name, item.mime_type, probe));
      }
      data.set("files", files);
    }

    bool ok = false;
    try {
      ok = navigator.call<bool>("canShare", data);
    } catch (...) {
      ok = false;
    }
    co_return ShareResult<bool>::Success(ok);
  }

  Task<ShareResult<ShareOutcome>> ShareAsync(WindowHandle owner,
                                             PreparedShareRequest request) override {
    if (!owner.IsOpen()) {
      co_return Failure<ShareOutcome>(ShareErrorCode::Unavailable,
                                      "The originating Web surface is unavailable");
    }

    auto data = emscripten::val::object();
    if (request.title) data.set("title", *request.title);
    if (request.text) data.set("text", *request.text);
    if (request.url) data.set("url", request.url->ToString());

    if (!request.attachments.empty()) {
      auto files = emscripten::val::array();
      for (const auto& attachment : request.attachments) {
        files.call<void>(
            "push", MakeJsFile(attachment.file_name, attachment.mime_type, attachment.memory_bytes));
      }
      data.set("files", files);
    }

    co_return co_await AwaitCallback<Outcome>(
        [data = std::move(data)](CallbackCompletion<Outcome> completion) -> std::function<void()> {
          const std::uint32_t id = g_next_share_id++;
          g_pending_shares.emplace(id, PendingWebShare{std::move(completion)});
          InvokeWebSharePromise(id, data.as_handle());
          return [id] { g_pending_shares.erase(id); };
        });
  }
};

} // namespace

std::shared_ptr<Backend> CreateBackend() {
  return std::make_shared<WebShareBackend>();
}

} // namespace huxerui::systemshare::detail
