#include "system_share_internal.h"
#include "systemshare_test_runtime.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace huxerui;
using namespace huxerui::systemshare;
using namespace huxerui::systemshare::detail;
using namespace huxerui::systemshare::testing;

int g_failures = 0;

void Expect(bool condition, const char* expr, int line) {
  if (!condition) {
    std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
    ++g_failures;
  }
}

#define EXPECT(expr) Expect(static_cast<bool>(expr), #expr, __LINE__)

Bytes MakeTextBytes(std::string_view text) {
  Bytes out(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    out[i] = static_cast<std::byte>(text[i]);
  }
  return out;
}

std::string BytesToString(const Bytes& bytes) {
  std::string out(bytes.size(), '\0');
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    out[i] = static_cast<char>(bytes[i]);
  }
  return out;
}

class FakeBackend final : public Backend {
public:
  ShareCapabilities capabilities{
      .can_share = true,
      .supports_text = true,
      .supports_url = true,
      .supports_files = true,
      .supports_multiple_files = true,
      .supports_mixed_content = true,
      .requires_user_activation = false,
      .reports_completion = true,
      .supports_anchor_rect = true,
  };
  bool use_file_staging = true;
  bool retain_staging_on_complete = false;
  bool hold_next_share = false;
  bool cancel_invoked = false;
  ShareResult<ShareOutcome> next_result =
      ShareResult<ShareOutcome>::Success(ShareOutcome{.status = ShareStatus::Completed,
                                                      .target_id = "test.target"});

  std::optional<std::string> last_title;
  std::optional<std::string> last_text;
  std::optional<Uri> last_url;
  std::vector<StagedAttachment> last_attachments;
  std::optional<File> last_staging_dir;
  std::optional<Rect> last_anchor_rect;
  std::optional<std::string> last_chooser_title;
  std::optional<CallbackCompletion<ShareResult<ShareOutcome>>> held_completion;
  int share_calls = 0;

  bool UsesFileStaging() const noexcept override { return use_file_staging; }

  Task<ShareResult<ShareCapabilities>> QueryCapabilitiesAsync() const override {
    co_return ShareResult<ShareCapabilities>::Success(capabilities);
  }

  Task<ShareResult<ShareOutcome>> ShareAsync(WindowHandle,
                                             PreparedShareRequest request) override {
    ++share_calls;
    last_title = request.title;
    last_text = request.text;
    last_url = request.url;
    last_attachments = request.attachments;
    last_anchor_rect = request.options.anchor_rect;
    last_chooser_title = request.options.chooser_title;
    last_staging_dir = request.staging ? request.staging->Directory() : std::nullopt;

    if (retain_staging_on_complete && request.staging) {
      request.staging->RetainForExternalHandoff();
    }

    if (hold_next_share) {
      hold_next_share = false;
      co_return co_await AwaitCallback<ShareResult<ShareOutcome>>(
          [this](CallbackCompletion<ShareResult<ShareOutcome>> completion) -> std::function<void()> {
            held_completion = std::move(completion);
            return [this] {
              cancel_invoked = true;
              held_completion.reset();
            };
          });
    }

    co_return next_result;
  }
};

void TestUtf8AndFileNames() {
  EXPECT(IsValidUtf8("hello"));
  EXPECT(IsValidUtf8("报告-2026.pdf"));
  EXPECT(!IsValidUtf8(std::string_view("a\0b", 3)));
  EXPECT(!IsValidUtf8("\xC0\xAF"));
  EXPECT(!IsValidUtf8("\xED\xA0\x80"));
  EXPECT(!IsValidUtf8("\xE2\x82"));

  EXPECT(IsValidFileName("report.pdf"));
  EXPECT(IsValidFileName("分享截图.png"));
  EXPECT(!IsValidFileName(""));
  EXPECT(!IsValidFileName("."));
  EXPECT(!IsValidFileName(".."));
  EXPECT(!IsValidFileName("a/b.txt"));
  EXPECT(!IsValidFileName("a\\b.txt"));
  EXPECT(!IsValidFileName("bad:name.txt"));
  EXPECT(!IsValidFileName(std::string(256, 'a')));
  EXPECT(IsValidFileName(std::string(255, 'a')));
}

void TestMimeAndCommonMime() {
  EXPECT(NormalizeMimeType("Text/Plain") == std::optional<std::string>("text/plain"));
  EXPECT(NormalizeMimeType("image/svg+xml") == std::optional<std::string>("image/svg+xml"));
  EXPECT(!NormalizeMimeType("text/plain; charset=utf-8").has_value());
  EXPECT(!NormalizeMimeType("invalid").has_value());
  EXPECT(!NormalizeMimeType("a/b/c").has_value());
  EXPECT(!NormalizeMimeType("/plain").has_value());
  EXPECT(!NormalizeMimeType("text/").has_value());

  EXPECT(InferMimeTypeFromFileName("photo.JPG") == "image/jpeg");
  EXPECT(InferMimeTypeFromFileName("doc.pdf") == "application/pdf");
  EXPECT(InferMimeTypeFromFileName("archive.zip") == "application/zip");
  EXPECT(InferMimeTypeFromFileName("README") == "application/octet-stream");
  EXPECT(InferMimeTypeFromFileName(".hidden") == "application/octet-stream");

  EXPECT(CommonMimeType({}) == "text/plain");
  EXPECT(CommonMimeType({StagedAttachment{.mime_type = "image/png"}}) == "image/png");
  EXPECT(CommonMimeType({StagedAttachment{.mime_type = "image/png"},
                         StagedAttachment{.mime_type = "image/jpeg"}}) == "image/*");
  EXPECT(CommonMimeType({StagedAttachment{.mime_type = "image/png"},
                         StagedAttachment{.mime_type = "application/pdf"}}) == "*/*");
}

void TestUniqueFileNamesAndUris() {
  std::vector<std::string> used;
  EXPECT(MakeUniqueFileName("photo.jpg", used) == "photo.jpg");
  EXPECT(MakeUniqueFileName("PHOTO.JPG", used) == "PHOTO (2).JPG");
  EXPECT(MakeUniqueFileName("photo.jpg", used) == "photo (3).jpg");
  EXPECT(MakeUniqueFileName("../escape/name.txt", used) == ".._escape_name.txt");
  EXPECT(MakeUniqueFileName("..", used) == "file.bin");

  EXPECT(IsAllowedShareUri(Uri("https://huxerui.dev/docs")));
  EXPECT(IsAllowedShareUri(Uri("HTTP://example.com:8080/path?q=1")));
  EXPECT(!IsAllowedShareUri(Uri("file:///tmp/a.txt")));
  EXPECT(!IsAllowedShareUri(Uri("javascript:alert(1)")));
  EXPECT(!IsAllowedShareUri(Uri("mailto:user@example.com")));
  EXPECT(!IsAllowedShareUri(Uri("https:/missing-authority")));
}

void TestContentAndOptionsValidation() {
  EXPECT(!ValidateShareContent(ShareContent{}).Succeeded());
  EXPECT(ValidateShareContent(ShareContent{.title = "Only title"}).Error().code ==
         ShareErrorCode::InvalidContent);
  EXPECT(ValidateShareContent(ShareContent{.url = Uri("file:///etc/passwd")}).Error().code ==
         ShareErrorCode::InvalidContent);
  EXPECT(ValidateShareContent(ShareContent{.attachments = {ShareAttachment{}}}).Error().code ==
         ShareErrorCode::InvalidContent);
  EXPECT(ValidateShareContent(ShareContent{.attachments = {ShareAttachment::FromBitmap(Bitmap{})}})
             .Error()
             .code == ShareErrorCode::InvalidContent);

  Bytes pixels(4, std::byte{0xFF});
  Bitmap bmp = Bitmap::FromRgba8(1, 1, pixels);
  EXPECT(ValidateShareContent(ShareContent{
             .attachments = {ShareAttachment::FromBitmap(
                 bmp, ImageEncodeOptions{.format = ImageFormat::Jpeg, .jpeg_quality = 101})}})
             .Error()
             .code == ShareErrorCode::InvalidContent);

  ShareContent too_many;
  for (std::size_t i = 0; i < kMaxAttachmentCount + 1; ++i) {
    too_many.attachments.push_back(
        ShareAttachment::FromBytes(Bytes{std::byte{1}}, "f" + std::to_string(i) + ".txt"));
  }
  EXPECT(ValidateShareContent(too_many).Error().code == ShareErrorCode::InvalidContent);

  EXPECT(ValidateShareOptions(ShareOptions{}).Succeeded());
  EXPECT(ValidateShareOptions(ShareOptions{.anchor_rect = Rect{10.0F, 20.0F, 100.0F, 40.0F}})
             .Succeeded());
  EXPECT(!ValidateShareOptions(ShareOptions{.anchor_rect = Rect{0.0F, 0.0F, 0.0F, 40.0F}})
              .Succeeded());
  EXPECT(!ValidateShareOptions(
              ShareOptions{.anchor_rect = Rect{std::numeric_limits<float>::quiet_NaN(), 0.0F,
                                               10.0F, 10.0F}})
              .Succeeded());
  EXPECT(!ValidateShareOptions(ShareOptions{.chooser_title = std::string("a\0b", 3)}).Succeeded());
}

void TestAllSixPlatformCapabilityProfiles() {
  auto fake = std::make_shared<FakeBackend>();
  SetBackendFactoryForTesting([fake] { return fake; });

  TestRuntime runtime;
  auto service = runtime.Service();

  const ShareContent text_link{
      .title = "Doc",
      .text = "Body",
      .url = Uri("https://huxerui.dev"),
  };
  const ShareContent multi_mixed{
      .text = "Two files",
      .attachments = {
          ShareAttachment::FromBytes(MakeTextBytes("a"), "a.txt"),
          ShareAttachment::FromBytes(MakeTextBytes("b"), "b.txt"),
      },
  };

  // Linux profile: no standard share sheet.
  fake->capabilities = ShareCapabilities{};
  EXPECT(runtime.RunTask(service->QueryCapabilitiesAsync()).Value().can_share == false);
  EXPECT(runtime.RunTask(service->CanShareAsync(text_link)).Value() == false);
  EXPECT(runtime.RunTask(service->CanShareAsync(ShareContent{})).Error().code ==
         ShareErrorCode::InvalidContent);

  // Web text-only profile: supports text and URL, requires user activation, no file support.
  fake->capabilities = ShareCapabilities{
      .can_share = true,
      .supports_text = true,
      .supports_url = true,
      .supports_files = false,
      .supports_multiple_files = false,
      .supports_mixed_content = false,
      .requires_user_activation = true,
      .reports_completion = true,
      .supports_anchor_rect = false,
  };
  EXPECT(runtime.RunTask(service->CanShareAsync(text_link)).Value() == true);
  EXPECT(runtime.RunTask(service->CanShareAsync(multi_mixed)).Value() == false);

  // Android / Windows profile: full support, Dispatched observability.
  fake->capabilities = ShareCapabilities{
      .can_share = true,
      .supports_text = true,
      .supports_url = true,
      .supports_files = true,
      .supports_multiple_files = true,
      .supports_mixed_content = true,
      .requires_user_activation = false,
      .reports_completion = false,
      .supports_anchor_rect = false,
  };
  EXPECT(runtime.RunTask(service->CanShareAsync(multi_mixed)).Value() == true);

  // macOS / iPadOS profile: full support, Completed/Dismissed observability, anchor rect.
  fake->capabilities.reports_completion = true;
  fake->capabilities.supports_anchor_rect = true;
  const auto apple_caps = runtime.RunTask(service->QueryCapabilitiesAsync());
  EXPECT(apple_caps.Succeeded());
  EXPECT(apple_caps->reports_completion);
  EXPECT(apple_caps->supports_anchor_rect);
  EXPECT(runtime.RunTask(service->CanShareAsync(multi_mixed)).Value() == true);

  SetBackendFactoryForTesting({});
}

void TestStagingDeduplicationAndRetention() {
  auto fake = std::make_shared<FakeBackend>();
  SetBackendFactoryForTesting([fake] { return fake; });

  TestRuntime runtime;
  auto service = runtime.Service();
  auto window = runtime.OpenTestWindow();

  const File source_file = runtime.TempDirectory().Child("report.txt");
  EXPECT(source_file.WriteString("file-body-123"));

  Bytes pixels(2 * 2 * 4, std::byte{0x7F});
  Bitmap bmp = Bitmap::FromRgba8(2, 2, std::move(pixels));

  // iOS/macOS style: immediate cleanup after completion.
  fake->retain_staging_on_complete = false;
  fake->next_result = ShareResult<ShareOutcome>::Success(
      ShareOutcome{.status = ShareStatus::Completed, .target_id = "com.apple.UIKit.activity.Copy"});

  auto completed = runtime.RunTask(service->ShareAsync(
      window,
      ShareContent{
          .title = "Bundle",
          .text = "Attached",
          .url = Uri("https://huxerui.dev"),
          .attachments = {
              ShareAttachment::FromFile(source_file),
              ShareAttachment::FromBytes(MakeTextBytes("second-copy"), "report.txt", "text/plain"),
              ShareAttachment::FromBitmap(bmp, ImageEncodeOptions{.format = ImageFormat::Png},
                                           ShareAttachmentMetadata{.file_name = "thumb.png"}),
          },
      },
      ShareOptions{.anchor_rect = Rect{12.0F, 24.0F, 80.0F, 32.0F}, .chooser_title = "Send"}));

  EXPECT(completed.Succeeded());
  EXPECT(completed->status == ShareStatus::Completed);
  EXPECT(completed->target_id == std::optional<std::string>("com.apple.UIKit.activity.Copy"));
  EXPECT(fake->last_attachments.size() == 3);
  EXPECT(fake->last_attachments[0].file_name == "report.txt");
  EXPECT(fake->last_attachments[1].file_name == "report (2).txt");
  EXPECT(fake->last_attachments[2].file_name == "thumb.png");
  EXPECT(fake->last_attachments[2].mime_type == "image/png");
  EXPECT(fake->last_attachments[2].size_bytes > 8);
  EXPECT(fake->last_anchor_rect.has_value());
  EXPECT(fake->last_chooser_title == std::optional<std::string>("Send"));
  EXPECT(fake->last_staging_dir.has_value());
  EXPECT(!fake->last_staging_dir->Exists());

  // Android/Windows style: retained staging directory for asynchronous external reads.
  fake->retain_staging_on_complete = true;
  fake->next_result = ShareResult<ShareOutcome>::Success(
      ShareOutcome{.status = ShareStatus::Dispatched, .target_id = std::nullopt});

  auto dispatched = runtime.RunTask(service->ShareAsync(
      window,
      ShareContent{
          .attachments = {ShareAttachment::FromFile(source_file)},
      }));
  EXPECT(dispatched.Succeeded());
  EXPECT(dispatched->status == ShareStatus::Dispatched);
  EXPECT(fake->last_staging_dir.has_value());
  EXPECT(fake->last_staging_dir->Exists());
  EXPECT(fake->last_attachments[0].staged_file.has_value());
  auto staged_read = fake->last_attachments[0].staged_file->ReadString();
  EXPECT(staged_read.Succeeded());
  EXPECT(staged_read.Value() == "file-body-123");

  // Web memory-backed path: no disk staging directory created.
  fake->use_file_staging = false;
  fake->retain_staging_on_complete = false;
  auto web_res = runtime.RunTask(service->ShareAsync(
      window,
      ShareContent{
          .attachments = {ShareAttachment::FromBytes(MakeTextBytes("web-bytes"), "payload.json")},
      }));
  EXPECT(web_res.Succeeded());
  EXPECT(!fake->last_staging_dir.has_value());
  EXPECT(fake->last_attachments.size() == 1);
  EXPECT(fake->last_attachments[0].memory_bytes != nullptr);
  EXPECT(BytesToString(*fake->last_attachments[0].memory_bytes) == "web-bytes");

  SetBackendFactoryForTesting({});
}

void TestErrorsBusyDismissalAndCancellation() {
  auto fake = std::make_shared<FakeBackend>();
  SetBackendFactoryForTesting([fake] { return fake; });

  TestRuntime runtime;
  auto service = runtime.Service();
  auto window = runtime.OpenTestWindow();

  // Directory rejected as InvalidContent.
  auto dir_res = runtime.RunTask(service->ShareAsync(
      window, ShareContent{.attachments = {ShareAttachment::FromFile(runtime.TempDirectory())}}));
  EXPECT(!dir_res.Succeeded());
  EXPECT(dir_res.Error().code == ShareErrorCode::InvalidContent);

  // Missing file rejected as ReadFailed with IoError.
  auto missing_res = runtime.RunTask(service->ShareAsync(
      window, ShareContent{
                  .attachments = {ShareAttachment::FromFile(runtime.TempDirectory().Child("missing.bin"))}}));
  EXPECT(!missing_res.Succeeded());
  EXPECT(missing_res.Error().code == ShareErrorCode::ReadFailed);
  EXPECT(missing_res.Error().io_error.has_value());

  // User dismissal is a successful ShareOutcome, not a ShareError.
  fake->next_result = ShareResult<ShareOutcome>::Success(
      ShareOutcome{.status = ShareStatus::Dismissed, .target_id = std::nullopt});
  auto dismissed = runtime.RunTask(service->ShareAsync(window, ShareContent{.text = "Cancel me"}));
  EXPECT(dismissed.Succeeded());
  EXPECT(dismissed->status == ShareStatus::Dismissed);

  // UserActivationRequired error propagation.
  fake->next_result = Failure<ShareOutcome>(ShareErrorCode::UserActivationRequired, "Gesture expired");
  auto gesture = runtime.RunTask(service->ShareAsync(window, ShareContent{.text = "Need click"}));
  EXPECT(!gesture.Succeeded());
  EXPECT(gesture.Error().code == ShareErrorCode::UserActivationRequired);

  // Concurrent presentation returns Busy; canceling the active task invokes backend cancellation
  // and releases the presentation slot for subsequent calls.
  fake->hold_next_share = true;
  fake->cancel_invoked = false;
  bool first_delivered = false;

  {
    auto scope = runtime.Tasks();
    TaskHandle handle = scope.Launch([service, window, &first_delivered]() -> Task<void> {
      (void)co_await service->ShareAsync(window, ShareContent{.text = "First"});
      first_delivered = true;
    });
    runtime.Pump();
    EXPECT(fake->held_completion.has_value());

    auto busy = runtime.RunTask(service->ShareAsync(window, ShareContent{.text = "Second"}));
    EXPECT(!busy.Succeeded());
    EXPECT(busy.Error().code == ShareErrorCode::Busy);

    handle.Cancel();
    runtime.Pump();
  }

  EXPECT(fake->cancel_invoked);
  EXPECT(!first_delivered);

  // After cancellation released the lease, a new share succeeds.
  fake->next_result = ShareResult<ShareOutcome>::Success(
      ShareOutcome{.status = ShareStatus::Completed, .target_id = std::nullopt});
  auto after_cancel = runtime.RunTask(service->ShareAsync(window, ShareContent{.text = "Third"}));
  EXPECT(after_cancel.Succeeded());
  EXPECT(after_cancel->status == ShareStatus::Completed);

  // Closed window returns Unavailable.
  window.Close();
  runtime.Pump();
  EXPECT(!window.IsOpen());
  auto closed_res = runtime.RunTask(service->ShareAsync(window, ShareContent{.text = "Closed"}));
  EXPECT(!closed_res.Succeeded());
  EXPECT(closed_res.Error().code == ShareErrorCode::Unavailable);

  SetBackendFactoryForTesting({});
}

} // namespace

int main() {
  try {
    TestUtf8AndFileNames();
    TestMimeAndCommonMime();
    TestUniqueFileNamesAndUris();
    TestContentAndOptionsValidation();
    TestAllSixPlatformCapabilityProfiles();
    TestStagingDeduplicationAndRetention();
    TestErrorsBusyDismissalAndCancellation();
  } catch (const std::exception& ex) {
    std::cerr << "[EXCEPTION] " << ex.what() << "\n";
    return EXIT_FAILURE;
  }

  if (g_failures != 0) {
    std::cerr << g_failures << " contract test assertion(s) failed.\n";
    return EXIT_FAILURE;
  }
  std::cout << "All Lib-SystemShare contract tests passed.\n";
  return EXIT_SUCCESS;
}
