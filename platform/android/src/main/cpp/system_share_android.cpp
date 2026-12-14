#include "../../../../../src/system_share_internal.h"

#include <huxerui/android/platform_registry.h>

#include <string>
#include <utility>

namespace huxerui::systemshare::detail {
namespace {

constexpr char kWindowModuleName[] = "huxerui.systemshare.android.window";
using Payload = PlatformPayload;
using Reply = ShareResult<Payload>;

struct ChannelLifetime {
  PlatformChannel channel;
  ~ChannelLifetime() { channel.Close(); }
};

ShareErrorCode MapPlatformErrorCode(const std::string& code) {
  if (code == "share/unsupported") return ShareErrorCode::Unsupported;
  if (code == "share/unavailable") return ShareErrorCode::Unavailable;
  if (code == "share/read") return ShareErrorCode::ReadFailed;
  if (code == "share/invalid") return ShareErrorCode::InvalidContent;
  return ShareErrorCode::PlatformFailure;
}

Task<Reply> Invoke(PlatformChannel channel, std::string method, Payload args = {}) {
  co_return co_await AwaitCallback<Reply>(
      [channel, method = std::move(method), args = std::move(args)](
          CallbackCompletion<Reply> completion) -> std::function<void()> {
        if (!channel.IsOpen()) {
          completion.Complete(Failure<Payload>(
              ShareErrorCode::Unavailable, "The Android SystemShare window attachment is unavailable"));
          return {};
        }
        const auto request = channel.Invoke(method, args, [completion](PlatformResult<Payload> result) {
          if (const auto* error = std::get_if<PlatformError>(&result)) {
            completion.Complete(Failure<Payload>(MapPlatformErrorCode(error->code), error->message));
          } else {
            completion.Complete(Reply::Success(std::get<Payload>(std::move(result))));
          }
        });
        return [channel, request] { (void)channel.Cancel(request); };
      });
}

class AndroidShareBackend final : public Backend {
public:
  void Register(ApplicationContext& context) override {
    android::JavaWindowPlatformModuleFactory<PlatformChannel> factory{
        .class_name = "org.huxerui.lib.systemshare.SystemShareModule$WindowFactory",
        .create = [](PlatformChannel channel) { return channel; },
    };
    context.RegisterPlatformModule<PlatformChannel>(kWindowModuleName, std::move(factory));
  }

  Task<ShareResult<ShareCapabilities>> QueryCapabilitiesAsync() const override {
    ShareCapabilities caps;
    caps.can_share = true;
    caps.supports_text = true;
    caps.supports_url = true;
    caps.supports_files = true;
    caps.supports_multiple_files = true;
    caps.supports_mixed_content = true;
    caps.requires_user_activation = false;
    caps.reports_completion = false;
    caps.supports_anchor_rect = false;
    co_return ShareResult<ShareCapabilities>::Success(caps);
  }

  Task<ShareResult<ShareOutcome>> ShareAsync(WindowHandle owner,
                                             PreparedShareRequest request) override {
    if (!owner.IsOpen()) {
      co_return Failure<ShareOutcome>(ShareErrorCode::Unavailable,
                                      "The originating Android window is unavailable");
    }

    PlatformChannel channel;
    try {
      channel = OpenPlatformModule<PlatformChannel>(kWindowModuleName);
    } catch (const std::exception& ex) {
      co_return Failure<ShareOutcome>(ShareErrorCode::Unavailable, ex.what());
    }
    ChannelLifetime lifetime{channel};

    Payload::Object args;
    if (request.title) args.emplace("title", Payload(*request.title));
    if (request.text) args.emplace("text", Payload(*request.text));
    if (request.url) args.emplace("url", Payload(request.url->ToString()));
    if (request.options.chooser_title) {
      args.emplace("chooserTitle", Payload(*request.options.chooser_title));
    }
    if (!request.attachments.empty()) {
      args.emplace("commonMime", Payload(CommonMimeType(request.attachments)));
      Payload::List files;
      files.reserve(request.attachments.size());
      for (const auto& attachment : request.attachments) {
        if (!attachment.staged_file) {
          co_return Failure<ShareOutcome>(ShareErrorCode::ReadFailed,
                                          "Missing staged file path for Android share");
        }
        Payload::Object item;
        item.emplace("path", Payload(attachment.staged_file->Path()));
        item.emplace("name", Payload(attachment.file_name));
        item.emplace("mime", Payload(attachment.mime_type));
        files.emplace_back(Payload(std::move(item)));
      }
      args.emplace("files", Payload(std::move(files)));
    }

    // Keep staged files readable for the external receiving app after Intent launch.
    if (request.staging) {
      request.staging->RetainForExternalHandoff();
    }

    auto reply = co_await Invoke(lifetime.channel, "share", Payload(std::move(args)));
    if (!reply.Succeeded()) {
      co_return ShareResult<ShareOutcome>::Failure(std::move(reply).Error());
    }

    ShareOutcome outcome;
    outcome.status = ShareStatus::Dispatched;
    if (reply.Value().Kind() == PlatformPayloadKind::Object) {
      const auto& fields = reply.Value().AsObject();
      if (const auto it = fields.find("targetId");
          it != fields.end() && it->second.Kind() == PlatformPayloadKind::String) {
        outcome.target_id = std::string(it->second.AsString());
      }
    }
    co_return ShareResult<ShareOutcome>::Success(std::move(outcome));
  }
};

} // namespace

std::shared_ptr<Backend> CreateBackend() {
  return std::make_shared<AndroidShareBackend>();
}

} // namespace huxerui::systemshare::detail
