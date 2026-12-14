#include "systemshare_test_runtime.h"

#include <cstdlib>
#include <iostream>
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

} // namespace

int main() {
  try {
    TestRuntime runtime;
    auto share = runtime.Service();
    auto window = runtime.OpenTestWindow();

    const auto caps_res = runtime.RunTask(share->QueryCapabilitiesAsync());
    EXPECT(caps_res.Succeeded());
    const auto& caps = caps_res.Value();

    EXPECT(!caps.requires_user_activation);
    EXPECT(!caps.reports_completion);
    EXPECT(!caps.supports_anchor_rect);
    if (caps.can_share) {
      EXPECT(caps.supports_text);
      EXPECT(caps.supports_url);
      EXPECT(caps.supports_files);
      EXPECT(caps.supports_multiple_files);
      EXPECT(caps.supports_mixed_content);
    }

    const ShareContent valid_content{
        .title = "Windows Test",
        .text = "Hello Windows Share",
        .url = Uri("https://huxerui.dev"),
        .attachments = {ShareAttachment::FromBytes(Bytes{std::byte{'a'}}, "hello.txt", "text/plain")},
    };
    const auto can_share = runtime.RunTask(share->CanShareAsync(valid_content));
    EXPECT(can_share.Succeeded());
    EXPECT(can_share.Value() == caps.can_share);

    const auto invalid = runtime.RunTask(share->CanShareAsync(ShareContent{}));
    EXPECT(!invalid.Succeeded());
    EXPECT(invalid.Error().code == ShareErrorCode::InvalidContent);

    const auto headless_res = runtime.RunTask(share->ShareAsync(window, valid_content));
    EXPECT(!headless_res.Succeeded());
    if (caps.can_share) {
      EXPECT(headless_res.Error().code == ShareErrorCode::Unavailable);
    } else {
      EXPECT(headless_res.Error().code == ShareErrorCode::Unsupported);
    }

    window.Close();
    runtime.Pump();
    const auto closed_res = runtime.RunTask(share->ShareAsync(window, ShareContent{.text = "Closed"}));
    EXPECT(!closed_res.Succeeded());
    EXPECT(closed_res.Error().code == ShareErrorCode::Unavailable);
  } catch (const std::exception& ex) {
    std::cerr << "[EXCEPTION] " << ex.what() << "\n";
    return EXIT_FAILURE;
  }

  if (g_failures != 0) {
    std::cerr << g_failures << " Windows backend test assertion(s) failed.\n";
    return EXIT_FAILURE;
  }
  std::cout << "All Lib-SystemShare Windows backend tests passed.\n";
  return EXIT_SUCCESS;
}
