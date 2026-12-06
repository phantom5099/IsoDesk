#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;

int g_failures = 0;

void Fail(const std::string& msg) {
    std::cerr << "[ARCH-FAIL] " << msg << "\n";
    ++g_failures;
}

std::string ToLowerAscii(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string TrimLeft(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
        sv.remove_prefix(1);
    }
    return std::string(sv);
}

bool IsForbiddenBucketName(std::string_view stem) {
    const std::string low = ToLowerAscii(stem);
    return low == "common" || low == "shared" || low == "util" ||
           low == "utils" || low == "helpers" || low == "misc";
}

bool IsAllowedInternalInclude(
    std::string_view from_layer,
    std::string_view from_worker_sub,
    std::string_view target_layer,
    std::string_view target_worker_sub) {
    if (from_layer == "core") {
        return target_layer == "core";
    }
    if (from_layer == "win32") {
        return target_layer == "win32" || target_layer == "core";
    }
    if (from_layer == "render") {
        return target_layer == "render" || target_layer == "win32" || target_layer == "core";
    }
    if (from_layer == "ui") {
        return target_layer == "ui" || target_layer == "render" ||
               target_layer == "win32" || target_layer == "core";
    }
    if (from_layer == "worker") {
        if (target_layer == "win32" || target_layer == "core") {
            return true;
        }
        if (target_layer == "worker") {
            // `rpc_engine` orchestrates all worker subdomains; leaf subdomains must stay mutually independent.
            if (from_worker_sub.empty()) {
                return true;
            }
            return target_worker_sub == from_worker_sub;
        }
        return false;
    }
    if (from_layer == "host") {
        return target_layer == "host" || target_layer == "win32" || target_layer == "core";
    }
    if (from_layer == "app") {
        return target_layer == "app" || target_layer == "ui" || target_layer == "render" ||
               target_layer == "host" || target_layer == "worker" ||
               target_layer == "win32" || target_layer == "core";
    }
    return false;
}

bool IsForbiddenSystemHeaderInCore(std::string_view angle_inc) {
    const std::string low = ToLowerAscii(angle_inc);
    static constexpr std::string_view kForbiddenPrefixes[] = {
        "windows", "winuser", "winbase", "winnls", "winhttp", "wincodec",
        "d3d", "d2d", "dxgi", "dwrite", "dcomp", "dwmapi",
        "uiautomation", "objbase", "ole2", "oleauto", "shlobj", "shellapi",
        "aclapi", "sddl", "tlhelp32", "psapi", "wtsapi32", "winrt/", "wrl/",
    };
    for (const auto pref : kForbiddenPrefixes) {
        if (low.starts_with(pref)) {
            return true;
        }
    }
    return false;
}

void SplitLayerAndSub(const fs::path& rel_to_src, std::string& out_layer, std::string& out_worker_sub) {
    out_layer.clear();
    out_worker_sub.clear();
    auto it = rel_to_src.begin();
    if (it == rel_to_src.end()) return;
    out_layer = it->generic_string();
    ++it;
    if (out_layer == "worker" && it != rel_to_src.end()) {
        auto next_it = it;
        ++next_it;
        if (next_it != rel_to_src.end()) {
            out_worker_sub = it->generic_string();
        }
    }
}

void CheckDirectoryLayout(const fs::path& src_root) {
    const std::set<std::string> allowed_top = {
        "app", "core", "host", "render", "ui", "win32", "worker",
    };
    const std::set<std::string> allowed_worker_subs = {
        "capture", "display", "input", "process", "uia",
    };

    for (const auto& entry : fs::directory_iterator(src_root)) {
        if (entry.is_directory()) {
            const std::string name = entry.path().filename().generic_string();
            if (!allowed_top.contains(name)) {
                Fail("Disallowed top-level directory under src/: " + name);
            }
        }
    }

    const fs::path worker_dir = src_root / "worker";
    if (fs::exists(worker_dir)) {
        for (const auto& entry : fs::directory_iterator(worker_dir)) {
            if (entry.is_directory()) {
                const std::string name = entry.path().filename().generic_string();
                if (!allowed_worker_subs.contains(name)) {
                    Fail("Disallowed subdirectory under src/worker/: " + name);
                }
            }
        }
    }

    for (const auto& entry : fs::recursive_directory_iterator(src_root)) {
        const std::string stem = entry.path().stem().generic_string();
        if (IsForbiddenBucketName(stem)) {
            Fail("Forbidden catch-all module/directory name (" + stem + "): " + entry.path().generic_string());
        }
        if (entry.is_directory()) {
            bool has_any_file = false;
            for (const auto& sub : fs::recursive_directory_iterator(entry.path())) {
                if (sub.is_regular_file()) {
                    has_any_file = true;
                    break;
                }
            }
            if (!has_any_file) {
                Fail("Empty directory without source files: " + entry.path().generic_string());
            }
        }
    }
}

void CheckSourceFileRules(const fs::path& src_root, const fs::path& file_path) {
    const fs::path rel = fs::relative(file_path, src_root);
    const std::string rel_str = rel.generic_string();
    std::string from_layer;
    std::string from_worker_sub;
    SplitLayerAndSub(rel, from_layer, from_worker_sub);

    std::ifstream in(file_path);
    if (!in) {
        Fail("Unable to read source file: " + rel_str);
        return;
    }

    int line_no = 0;
    int consecutive_comment_lines = 0;
    bool in_block_comment = false;

    std::string line;
    while (std::getline(in, line)) {
        ++line_no;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const std::string trimmed = TrimLeft(line);

        // Enforce <= 3 lines per comment block (`AGENTS.md` §6.2).
        if (in_block_comment) {
            ++consecutive_comment_lines;
            if (consecutive_comment_lines > 3) {
                Fail(rel_str + ":" + std::to_string(line_no) + " exceeds 3-line comment block limit");
            }
            if (trimmed.find("*/") != std::string::npos) {
                in_block_comment = false;
                consecutive_comment_lines = 0;
            }
            continue;
        }
        if (trimmed.starts_with("/*")) {
            consecutive_comment_lines = 1;
            if (trimmed.find("*/", 2U) == std::string::npos) {
                in_block_comment = true;
            } else {
                consecutive_comment_lines = 0;
            }
            continue;
        }
        if (trimmed.starts_with("//")) {
            ++consecutive_comment_lines;
            if (consecutive_comment_lines > 3) {
                Fail(rel_str + ":" + std::to_string(line_no) + " exceeds 3-line comment block limit");
            }
            continue;
        }
        consecutive_comment_lines = 0;

        // Ban residual `peek::` / `PEEK_` legacy identifiers (`src/AGENTS.md` §3).
        if (line.find("peek::") != std::string::npos ||
            line.find("namespace peek") != std::string::npos ||
            line.find("PEEK_") != std::string::npos) {
            Fail(rel_str + ":" + std::to_string(line_no) + " contains legacy peek:: / PEEK_ identifier");
        }

        // Upstream protocol and compositor must stay free of concrete downstream tool/window-class branches.
        if ((rel_str == "core/mcp_protocol.hpp" || rel_str == "core/mcp_protocol.cpp") &&
            line.find("desktop_") != std::string::npos) {
            Fail(rel_str + ":" + std::to_string(line_no) + " hardcodes downstream desktop_* tool name in core/mcp");
        }
        if (rel_str == "worker/capture/screen_compositor.cpp" &&
            (line.find("Chrome_WidgetWin_1") != std::string::npos || line.find("SDL_app") != std::string::npos)) {
            Fail(rel_str + ":" + std::to_string(line_no) + " hardcodes app window class in ScreenCompositor");
        }

        if (trimmed.starts_with("#include")) {
            if (const auto q1 = trimmed.find('"'); q1 != std::string::npos) {
                const auto q2 = trimmed.find('"', q1 + 1U);
                if (q2 != std::string::npos && q2 > q1 + 1U) {
                    const std::string inc_rel = trimmed.substr(q1 + 1U, q2 - q1 - 1U);
                    std::string target_layer;
                    std::string target_worker_sub;
                    SplitLayerAndSub(fs::path(inc_rel), target_layer, target_worker_sub);
                    if (!IsAllowedInternalInclude(from_layer, from_worker_sub, target_layer, target_worker_sub)) {
                        Fail(rel_str + ":" + std::to_string(line_no) +
                             " violates unidirectional layer DAG by including \"" + inc_rel + "\"");
                    }
                }
            } else if (from_layer == "core") {
                if (const auto a1 = trimmed.find('<'); a1 != std::string::npos) {
                    const auto a2 = trimmed.find('>', a1 + 1U);
                    if (a2 != std::string::npos && a2 > a1 + 1U) {
                        const std::string sys_inc = trimmed.substr(a1 + 1U, a2 - a1 - 1U);
                        if (IsForbiddenSystemHeaderInCore(sys_inc)) {
                            Fail(rel_str + ":" + std::to_string(line_no) +
                                 " core/ must stay OS-free, forbidden header <" + sys_inc + ">");
                        }
                    }
                }
            }
        }
    }
}

} // namespace

int main() {
    const fs::path repo_root(ISODESK_SOURCE_DIR);
    const fs::path src_root = repo_root / "src";
    if (!fs::exists(src_root)) {
        Fail("src/ directory not found at " + src_root.generic_string());
        return 1;
    }

    CheckDirectoryLayout(src_root);

    int checked_files = 0;
    for (const auto& entry : fs::recursive_directory_iterator(src_root)) {
        if (!entry.is_regular_file()) continue;
        const std::string ext = ToLowerAscii(entry.path().extension().generic_string());
        if (ext == ".hpp" || ext == ".h" || ext == ".cpp") {
            CheckSourceFileRules(src_root, entry.path());
            ++checked_files;
        }
    }

    if (checked_files == 0) {
        Fail("No C++ source files inspected under src/");
    }

    if (g_failures == 0) {
        std::cout << "[PASS] Architecture guard verified " << checked_files << " source files cleanly.\n";
        return 0;
    }
    std::cerr << "[FAIL] " << g_failures << " architecture violations detected.\n";
    return 1;
}
