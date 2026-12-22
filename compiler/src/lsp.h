// `calx lsp`: a language server, which tells an editor what the compiler knows about a file as
// it's written: errors, what a name is and where it's defined, what could come next.
#pragma once

#include <string>
#include <vector>

namespace calx {

// Answers an editor over standard input and output until it hangs up. Returns the exit status.
int run_lsp(const std::vector<std::string>& args);

}  // namespace calx
