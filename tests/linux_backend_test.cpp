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
  TestRuntime runtime;
  auto share = runtime.Service();
  auto window = runtime.OpenTestWindow();

  const auto caps_res = runtime.RunTask(share->QueryCapabilitiesAsync());
  EXPECT(caps_res.Succeeded());
  EXPECT(caps_res.Value() == ShareCapabilities{});

  const auto can_share = runtime.RunTask(share->CanShareAsync(ShareContent{
      .title = "Linux Test",
      .text = "Hello Linux",
      .url = Uri("https://huxerui.dev"),
  }));
  EXPECT(can_share.Succeeded());
  EXPECT(can_share.Value() == false);

  const auto invalid = runtime.RunTask(share->CanShareAsync(ShareContent{}));
  EXPECT(!invalid.Succeeded());
  EXPECT(invalid.Error().code == ShareErrorCode::InvalidContent);

  const auto share_res = runtime.RunTask(share->ShareAsync(window, ShareContent{.text = "Hello"}));
  EXPECT(!share_res.Succeeded());
  EXPECT(share_res.Error().code == ShareErrorCode::Unsupported);

  window.Close();
  runtime.Pump();
  const auto closed_res = runtime.RunTask(share->ShareAsync(window, ShareContent{.text = "Closed"}));
  EXPECT(!closed_res.Succeeded());
  EXPECT(closed_res.Error().code == ShareErrorCode::Unavailable);

  if (g_failures != 0) {
    std::cerr << g_failures << " Linux backend test assertion(s) failed.\n";
    return EXIT_FAILURE;
  }
  std::cout << "All Lib-SystemShare Linux backend tests passed.\n";
  return EXIT_SUCCESS;
}
