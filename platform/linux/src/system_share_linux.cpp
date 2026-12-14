#include "../../../src/system_share_internal.h"

namespace huxerui::systemshare::detail {
namespace {

// Linux desktops and xdg-desktop-portal do not provide a standard cross-desktop Share Sheet portal
// (OpenURI and Email portals have different user semantics). Report capabilities honestly so
// applications can adapt cleanly (e.g. falling back to Clipboard or FilePicker::SaveFileAsync).
class LinuxShareBackend final : public Backend {
public:
  Task<ShareResult<ShareCapabilities>> QueryCapabilitiesAsync() const override {
    co_return ShareResult<ShareCapabilities>::Success(ShareCapabilities{});
  }

  Task<ShareResult<ShareOutcome>> ShareAsync(WindowHandle, PreparedShareRequest) override {
    co_return Failure<ShareOutcome>(
        ShareErrorCode::Unsupported,
        "Native system share sheet is not available on this Linux desktop environment");
  }
};

} // namespace

std::shared_ptr<Backend> CreateBackend() {
  return std::make_shared<LinuxShareBackend>();
}

} // namespace huxerui::systemshare::detail
