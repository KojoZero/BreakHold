#pragma once

namespace rb::update_check {
// At startup, one HTTPS request (on its own thread, WinHTTP loaded then) for the latest release of the mod on GitHub
// (kRepo's releases/latest: its tag, e.g. "v1.0.0-beta.2"), compared with net_display::version(). Nothing else is sent
// or kept; no file is written. Lines tagged [update]. ini [debug] update_check=0: no request;
// [debug] update_test_tag=v9.9.9: that tag instead of the request (to see the notice).
void install();
// 0: not known yet (the check hasn't finished, or is off), 1: no newer release, 2: a newer release exists,
// 3: the check failed (no answer, no public release, no version tag).
int state();
}  // namespace rb::update_check
