// kurono.wiauto=<mode>: headless proof of the wi-fi auto-start path (with
// kurono.kld.auto=hwsim as the test card). test only.
#pragma once

namespace WifiAuto {
void BootInit(const char* cmdline);
bool Wanted();
[[noreturn]] void Entry();
}  // namespace WifiAuto
