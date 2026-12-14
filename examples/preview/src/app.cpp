#include <huxerui/huxerui.h>
#include <huxerui/systemshare.h>

#include <string>
#include <utility>
#include <vector>

using namespace huxerui;
using namespace huxerui::systemshare;

namespace {

std::string FormatOutcome(const ShareResult<ShareOutcome>& result) {
  if (!result.Succeeded()) {
    const auto& err = result.Error();
    return "Share failed: " + err.message;
  }
  const auto& outcome = result.Value();
  std::string status = "Dispatched";
  if (outcome.status == ShareStatus::Completed) status = "Completed";
  else if (outcome.status == ShareStatus::Dismissed) status = "Dismissed";
  if (outcome.target_id && !outcome.target_id->empty()) {
    return status + " (target: " + *outcome.target_id + ")";
  }
  return status;
}

std::string FormatCapabilities(const ShareCapabilities& caps) {
  auto flag = [](bool value) { return value ? "yes" : "no"; };
  return std::string("can_share=") + flag(caps.can_share) +
         ", text=" + flag(caps.supports_text) +
         ", url=" + flag(caps.supports_url) +
         ", files=" + flag(caps.supports_files) +
         ", multi=" + flag(caps.supports_multiple_files) +
         ", mixed=" + flag(caps.supports_mixed_content) +
         ", user_gesture=" + flag(caps.requires_user_activation) +
         ", completion=" + flag(caps.reports_completion) +
         ", anchor=" + flag(caps.supports_anchor_rect);
}

} // namespace

[[huxerui::composable]]
View SharePreviewPage() {
  const auto share = UseService<ShareService>();
  const auto picker = UseService<FilePicker>();
  const auto window = UseWindow();
  const auto tasks = UseTaskScope();

  auto status = UseState(std::string("Ready."));
  auto capabilities_text = UseState(std::string("Querying capabilities..."));
  auto can_share = UseState(false);

  Lifecycle([share, tasks, capabilities_text, can_share] {
    tasks.Launch([share, capabilities_text, can_share]() -> Task<void> {
      auto result = co_await share->QueryCapabilitiesAsync();
      if (!result.Succeeded()) {
        capabilities_text = "Capability query failed: " + result.Error().message;
        can_share = false;
      } else {
        capabilities_text = FormatCapabilities(result.Value());
        can_share = result.Value().can_share;
      }
    });
    return [] {};
  });

  return Column {
      Text("Lib-SystemShare Preview"),
      Text(capabilities_text),
      Text(status),
      Row {
          Button("Share Text & Link")
              .OnClick([share, window, tasks, status] {
                tasks.Launch([share, window, status]() -> Task<void> {
                  status = "Opening system share sheet...";
                  auto result = co_await share->ShareAsync(
                      window,
                      ShareContent{
                          .title = "HuxerUI",
                          .text = "Cross-platform C++20 UI framework",
                          .url = Uri("https://github.com/HuxerUI/HuxerUI"),
                      },
                      ShareOptions{.chooser_title = "Share HuxerUI"});
                  status = FormatOutcome(result);
                });
              })
              .With(Enabled(can_share)),
          Button("Share Generated Note")
              .OnClick([share, window, tasks, status] {
                tasks.Launch([share, window, status]() -> Task<void> {
                  status = "Preparing note attachment...";
                  const std::string body = "Hello from HuxerUI::SystemShare!\n";
                  Bytes bytes(body.size());
                  for (std::size_t i = 0; i < body.size(); ++i) {
                    bytes[i] = static_cast<std::byte>(body[i]);
                  }
                  auto result = co_await share->ShareAsync(
                      window,
                      ShareContent{
                          .title = "Generated Note",
                          .attachments = {ShareAttachment::FromBytes(std::move(bytes), "note.txt",
                                                                     "text/plain")},
                      });
                  status = FormatOutcome(result);
                });
              })
              .With(Enabled(can_share)),
          Button("Share Rendered Bitmap")
              .OnClick([share, window, tasks, status] {
                tasks.Launch([share, window, status]() -> Task<void> {
                  status = "Rendering bitmap...";
                  auto rendered = Bitmap::Render({320.0F, 180.0F}, 2.0F, [](PaintContext& paint, Size size) {
                    paint.DrawRect({0.0F, 0.0F, size.width, size.height}, Color::Rgb(0x1E, 0x29, 0x3B));
                    paint.DrawRect({20.0F, 20.0F, size.width - 40.0F, size.height - 40.0F},
                                   Color::Rgb(0x38, 0xBD, 0xF8));
                  });
                  if (!rendered.Succeeded()) {
                    status = "Could not render bitmap";
                    co_return;
                  }
                  auto result = co_await share->ShareAsync(
                      window,
                      ShareContent{
                          .title = "HuxerUI Snapshot",
                          .attachments = {ShareAttachment::FromBitmap(
                              std::move(rendered).Value(),
                              ImageEncodeOptions{.format = ImageFormat::Png},
                              ShareAttachmentMetadata{.file_name = "huxerui-card.png"})},
                      });
                  status = FormatOutcome(result);
                });
              })
              .With(Enabled(can_share)),
          Button("Pick & Share Files")
              .OnClick([share, picker, window, tasks, status] {
                tasks.Launch([share, picker, window, status]() -> Task<void> {
                  auto picked = co_await picker->OpenFilesAsync();
                  if (picked.empty()) {
                    status = "No files selected.";
                    co_return;
                  }
                  std::vector<ShareAttachment> attachments;
                  attachments.reserve(picked.size());
                  for (auto& ref : picked) {
                    attachments.push_back(ShareAttachment::FromFileReference(std::move(ref)));
                  }
                  status = "Sharing " + std::to_string(attachments.size()) + " file(s)...";
                  auto result = co_await share->ShareAsync(
                      window,
                      ShareContent{
                          .title = "Shared Files",
                          .attachments = std::move(attachments),
                      });
                  status = FormatOutcome(result);
                });
              })
              .With(Enabled(can_share && picker->CanOpenFiles())),
      }.With(Spacing(8.0F)),
  }.With(Padding(24.0F), Spacing(12.0F));
}

View App() {
  return MaterialTheme {SharePreviewPage()};
}

const Application application{
    App,
    {
        .window = {
            .title = "SystemShare Preview",
            .initial_size = {720.0F, 360.0F},
        },
        .application_hooks = {huxerui::systemshare::Install},
    },
};
