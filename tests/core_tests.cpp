#include "core/agent_seat_model.hpp"
#include "core/error.hpp"
#include "core/mcp_protocol.hpp"
#include "core/spring.hpp"
#include "core/types.hpp"

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                     \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #cond << "\n"; \
            ++g_failures;                                                                     \
        }                                                                                     \
    } while (0)

void TestTypesDpiAndSpring() {
    using namespace peek::core;

    const DipSize card_dip{208.0f, 148.0f};
    const PxSize card_px = ToPx(card_dip, 1.5f);
    EXPECT_TRUE(card_px.width == 312 && card_px.height == 222);

    Spring1D sp(0.88f, {420.0f, 30.0f});
    sp.SetTarget(1.0f);
    for (int i = 0; i < 90; ++i) {
        (void)sp.Step(1.0f / 60.0f);
    }
    EXPECT_TRUE(sp.IsSettled());
    EXPECT_TRUE(std::abs(sp.Value() - 1.0f) < 0.002f);
}

void TestMcpProtocolAndAgentSeatModel() {
    using namespace peek::core;

    // 1. JSON-RPC 2.0 parsing including UTF-8 BOM, Unicode escapes & surrogate pairs
    const std::string bom_line =
        "\xEF\xBB\xBF"
        R"({"jsonrpc":"2.0","id":42,"method":"tools/call","params":{"name":"desktop_request_human_help","arguments":{"reason":"\u8bf7\u626b\u7801\ud83d\ude80","timeout_sec":90,"mount_paths":["C:\\Work","D:\\Data"]}}})";
    const auto req = McpProtocol::ParseJsonRpcLine(bom_line);
    EXPECT_TRUE(req.has_value());
    EXPECT_TRUE(req->has_id);
    EXPECT_TRUE(req->id_raw_json == "42");
    EXPECT_TRUE(req->method == "tools/call");
    EXPECT_TRUE(req->params.GetString("name") == "desktop_request_human_help");
    const JsonValue* args = req->params.Find("arguments");
    EXPECT_TRUE(args != nullptr);
    EXPECT_TRUE(args->GetString("reason") == "请扫码🚀");
    EXPECT_TRUE(args->GetInt("timeout_sec") == 90);
    const auto mounts = args->GetStringArray("mount_paths");
    EXPECT_TRUE(mounts.size() == 2U && mounts[0] == "C:\\Work" && mounts[1] == "D:\\Data");

    // 2. Verify tools/list generates 100% valid parseable JSON with all 9 Desktop-as-MCP tools
    const std::string tools_resp = McpProtocol::BuildToolsListResponse("\"req-7\"");
    const auto tools_doc = McpProtocol::ParseJson(tools_resp);
    EXPECT_TRUE(tools_doc.has_value());
    const JsonValue* result_obj = tools_doc->Find("result");
    EXPECT_TRUE(result_obj != nullptr);
    const JsonValue* tools_arr = result_obj->Find("tools");
    EXPECT_TRUE(tools_arr != nullptr && tools_arr->IsArray() && tools_arr->arr_val.size() == 9U);

    // 3. Verify ToolCall text + image response round-trip
    const std::vector<std::uint8_t> raw_bytes = {0xFFU, 0xD8U, 0xFFU, 0xE0U, 0x00U, 0x10U, 0x4AU};
    const std::string b64 = AgentSeatModel::EncodeBase64(raw_bytes);
    const auto decoded = AgentSeatModel::DecodeBase64(b64);
    EXPECT_TRUE(decoded == raw_bytes);

    McpToolCallResult call_res{};
    call_res.is_error = false;
    call_res.text_utf8 = "Observed \"Confirm\" button\nLine 2";
    call_res.image_base64 = b64;
    call_res.image_mime_type = "image/jpeg";
    const std::string call_json = McpProtocol::BuildToolCallResponse("99", call_res);
    const auto call_doc = McpProtocol::ParseJson(call_json);
    EXPECT_TRUE(call_doc.has_value());
    EXPECT_TRUE(call_doc->GetInt("id") == 99);

    // 4. Verify UIA semantic tree pruning & deterministic [#id] anchoring
    std::vector<RawUiaNode> raw_uia = {
        {10, 1, "Pane", "", "", "", {0, 0, 800, 600}, true, false, false},
        {11, 2, "Button", "HiddenBtn", "", "", {10, 10, 80, 30}, true, true, true},
        {12, 2, "Button", "Tiny", "", "", {10, 10, 1, 1}, true, false, true},
        {13, 2, "Button", "确定", "", "okBtn", {200, 300, 100, 40}, true, false, true},
        {14, 2, "Button", "确定", "", "okBtn2", {201, 300, 100, 40}, true, false, true},
        {15, 2, "Edit", "用户名", "alice", "userBox", {200, 180, 220, 32}, true, false, true},
    };
    const auto pruned = AgentSeatModel::PruneAndAnchorUiaTree(raw_uia, 50);
    EXPECT_TRUE(pruned.size() == 2U);
    EXPECT_TRUE(pruned[0].anchor_id == 1U && pruned[0].name_utf8 == "确定");
    EXPECT_TRUE(pruned[1].anchor_id == 2U && pruned[1].value_utf8 == "alice");

    // 5. Verify Chromium / VS Code single-instance profile isolation, DComp disable & CDP flag injection
    const std::string edge_args = AgentSeatModel::BuildIsolatedAppArgs(
        "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
        "https://www.bilibili.com",
        "C:\\Iso\\Prof",
        true);
    EXPECT_TRUE(edge_args.find("--user-data-dir=\"C:\\Iso\\Prof\\browser_profile\"") != std::string::npos);
    EXPECT_TRUE(edge_args.find("--remote-debugging-port=0") != std::string::npos);
    EXPECT_TRUE(edge_args.find("--disable-direct-composition") != std::string::npos);
    EXPECT_TRUE(edge_args.find("https://www.bilibili.com") != std::string::npos);

    const std::string custom_udd_args = AgentSeatModel::BuildIsolatedAppArgs(
        "chrome.exe",
        "--user-data-dir=\"C:\\Custom\\Prof\" https://example.com",
        "C:\\Iso\\Prof",
        true);
    EXPECT_TRUE(custom_udd_args.find("--user-data-dir=\"C:\\Custom\\Prof\"") != std::string::npos);
    EXPECT_TRUE(custom_udd_args.find("--disable-direct-composition") != std::string::npos);
    EXPECT_TRUE(custom_udd_args.find("--remote-debugging-port=0") != std::string::npos);
}

} // namespace

int main() {
    TestTypesDpiAndSpring();
    TestMcpProtocolAndAgentSeatModel();

    if (g_failures == 0) {
        std::cout << "[PASS] All iso_core unit tests passed.\n";
        return 0;
    }
    std::cerr << "[FAIL] " << g_failures << " test assertions failed.\n";
    return 1;
}
