#pragma once

#include <string>

namespace ff {

/// Run the ANSI terminal UI.  Returns 0 on clean exit, non-zero on error.
/// The UI talks to the daemon (or runs standalone if opts.only_path is set).
int run_tui(const std::string& only_path);

} // namespace ff
