#pragma once

#include <string>
#include <vector>

namespace Vixen::Editor {

struct ToolResult {
    int exitCode = -1;    // -1: the program did not start or did not end normally
    std::string output;   // everything it printed, on both streams
};

// Starts `program` with `arguments` (UTF-8, passed on as they are: no shell reads them), waits until it
// ends and returns what it printed. Blocks the calling thread.
ToolResult RunTool(const std::string& program, const std::vector<std::string>& arguments);

}  // namespace Vixen::Editor
