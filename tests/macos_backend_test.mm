#import <Foundation/Foundation.h>

#include "systemshare_test_runtime.h"

#include <cstdlib>
#include <iostream>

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

} // namespace

int main() {
  @autoreleasepool {
    TestRuntime runtime;
    auto share = runtime.Service();
    auto window = runtime.OpenTestWindow();

    const auto caps_res = runtime.RunTask(share->QueryCapabilitiesAsync());
    EXPECT(caps_res.Succeeded());
    const auto& caps = caps_res.Value();
    EXPECT(caps.can_share);
    EXPECT(caps.supports_text);
    EXPECT(caps.supports_url);
    EXPECT(caps.supports_files);
    EXPECT(caps.supports_multiple_files);
    EXPECT(caps.supports_mixed_content);
    EXPECT(!caps.requires_user_activation);
    EXPECT(caps.reports_completion);
    EXPECT(caps.supports_anchor_rect);

    const ShareContent content{
        .title = "macOS Share Test",
        .text = "Hello macOS",
        .url = Uri("https://huxerui.dev"),
        .attachments = {ShareAttachment::FromBytes(Bytes{std::byte{'m'}}, "note.txt", "text/plain")},
    };
    const auto can_share = runtime.RunTask(share->CanShareAsync(content));
    EXPECT(can_share.Succeeded());
    EXPECT(can_share.Value() == true);

    const auto invalid_anchor = runtime.RunTask(share->ShareAsync(
        window, content, ShareOptions{.anchor_rect = Rect{0.0F, 0.0F, -10.0F, 20.0F}}));
    EXPECT(!invalid_anchor.Succeeded());
    EXPECT(invalid_anchor.Error().code == ShareErrorCode::InvalidContent);

    // Headless TestUiWindow has no NSWindow attachment; ShareAsync reports Unavailable cleanly.
    const auto headless_res = runtime.RunTask(share->ShareAsync(
        window, content, ShareOptions{.anchor_rect = Rect{10.0F, 20.0F, 120.0F, 36.0F}}));
    EXPECT(!headless_res.Succeeded());
    EXPECT(headless_res.Error().code == ShareErrorCode::Unavailable);

    window.Close();
    runtime.Pump();
    const auto closed_res = runtime.RunTask(share->ShareAsync(window, ShareContent{.text = "Closed"}));
    EXPECT(!closed_res.Succeeded());
    EXPECT(closed_res.Error().code == ShareErrorCode::Unavailable);
  }

  if (g_failures != 0) {
    std::cerr << g_failures << " macOS backend test assertion(s) failed.\n";
    return EXIT_FAILURE;
  }
  std::cout << "All Lib-SystemShare macOS backend tests passed.\n";
  return EXIT_SUCCESS;
}
