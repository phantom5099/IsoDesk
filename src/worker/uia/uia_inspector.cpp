#include "worker/uia/uia_inspector.hpp"

#include "core/text_codec.hpp"
#include "win32/utf8.hpp"
#include "win32/window_probe.hpp"

#include <algorithm>
#include <cwchar>
#include <format>

namespace isodesk::worker {

namespace {

std::string ControlTypeName(CONTROLTYPEID id) {
    switch (id) {
        case UIA_ButtonControlTypeId: return "Button";
        case UIA_EditControlTypeId: return "Edit";
        case UIA_TextControlTypeId: return "Text";
        case UIA_CheckBoxControlTypeId: return "CheckBox";
        case UIA_RadioButtonControlTypeId: return "RadioButton";
        case UIA_ComboBoxControlTypeId: return "ComboBox";
        case UIA_ListItemControlTypeId: return "ListItem";
        case UIA_MenuItemControlTypeId: return "MenuItem";
        case UIA_TabItemControlTypeId: return "TabItem";
        case UIA_HyperlinkControlTypeId: return "Link";
        case UIA_TreeItemControlTypeId: return "TreeItem";
        case UIA_SliderControlTypeId: return "Slider";
        case UIA_DocumentControlTypeId: return "Document";
        case UIA_DataItemControlTypeId: return "DataItem";
        case UIA_WindowControlTypeId: return "Window";
        case UIA_PaneControlTypeId: return "Pane";
        case UIA_GroupControlTypeId: return "Group";
        case UIA_ToolBarControlTypeId: return "ToolBar";
        case UIA_MenuBarControlTypeId: return "MenuBar";
        default: return "Control";
    }
}

bool IsInteractiveControlType(CONTROLTYPEID id) noexcept {
    switch (id) {
        case UIA_ButtonControlTypeId:
        case UIA_EditControlTypeId:
        case UIA_CheckBoxControlTypeId:
        case UIA_RadioButtonControlTypeId:
        case UIA_ComboBoxControlTypeId:
        case UIA_ListItemControlTypeId:
        case UIA_MenuItemControlTypeId:
        case UIA_TabItemControlTypeId:
        case UIA_HyperlinkControlTypeId:
        case UIA_TreeItemControlTypeId:
        case UIA_SliderControlTypeId:
        case UIA_DataItemControlTypeId:
            return true;
        default:
            return false;
    }
}

std::string ReadWindowTitleNonBlocking(HWND hwnd) {
    wchar_t title_buf[256]{};
    // `InternalGetWindowText` reads kernel `tagWND` text directly without sending synchronous `WM_GETTEXT`.
    const int n = InternalGetWindowText(hwnd, title_buf, static_cast<int>(std::size(title_buf)));
    if (n > 0) {
        return win32::WideToUtf8(std::wstring_view(title_buf, static_cast<std::size_t>(n)));
    }
    if (!IsHungAppWindow(hwnd)) {
        DWORD_PTR copied = 0;
        if (SendMessageTimeoutW(
                hwnd,
                WM_GETTEXT,
                std::size(title_buf),
                reinterpret_cast<LPARAM>(title_buf),
                SMTO_ABORTIFHUNG | SMTO_BLOCK,
                30U,
                &copied) != 0 &&
            copied > 0) {
            title_buf[std::min<std::size_t>(copied, std::size(title_buf) - 1U)] = L'\0';
            return win32::WideToUtf8(title_buf);
        }
    }
    return {};
}

} // namespace

bool UiaInspector::Initialize() noexcept {
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia_))) ||
        !uia_) {
        return false;
    }

    // Override Windows UIA's default 20,000ms `TransactionTimeout` so mid-call freezes fail fast (`S-W01`).
    win32::ComPtr<IUIAutomation2> uia2;
    if (SUCCEEDED(uia_.As(&uia2)) && uia2) {
        (void)uia2->put_ConnectionTimeout(500);
        (void)uia2->put_TransactionTimeout(800);
    }
    return true;
}

bool UiaInspector::IsPureCanvasWindowClass(std::string_view class_utf8) noexcept {
    return class_utf8 == "SDL_app" || class_utf8 == "GLFW30" || class_utf8 == "LWJGL";
}

std::vector<core::AgentWindowSummary> UiaInspector::EnumerateWindows(
    std::string_view title_filter_utf8,
    const std::unordered_set<DWORD>& tracked_pids,
    bool host_fallback_mode) const {
    struct EnumCtx {
        const std::unordered_set<DWORD>* tracked;
        bool host_mode;
        std::string filter_lower;
        HWND fg_hwnd;
        DWORD self_pid;
        std::vector<core::AgentWindowSummary> out;
    } ctx{
        &tracked_pids,
        host_fallback_mode,
        core::AsciiLower(title_filter_utf8),
        GetForegroundWindow(),
        GetCurrentProcessId(),
        {},
    };

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            if (!IsWindowVisible(hwnd)) {
                return TRUE;
            }
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == 0 || pid == c->self_pid) {
                return TRUE;
            }
            if (c->host_mode && !c->tracked->contains(pid)) {
                return TRUE;
            }

            RECT rc{};
            if (!GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 16 || (rc.bottom - rc.top) < 16) {
                return TRUE;
            }

            wchar_t cls_buf[128]{};
            GetClassNameW(hwnd, cls_buf, static_cast<int>(std::size(cls_buf)));
            if (wcscmp(cls_buf, L"Progman") == 0 || wcscmp(cls_buf, L"WorkerW") == 0) {
                return TRUE;
            }

            std::string title_utf8 = ReadWindowTitleNonBlocking(hwnd);
            std::string cls_utf8 = win32::WideToUtf8(cls_buf);
            if (title_utf8.empty() && cls_utf8 == "IME") {
                return TRUE;
            }

            if (!c->filter_lower.empty()) {
                if (core::AsciiLower(title_utf8).find(c->filter_lower) == std::string::npos &&
                    core::AsciiLower(cls_utf8).find(c->filter_lower) == std::string::npos) {
                    return TRUE;
                }
            }

            core::AgentWindowSummary s{};
            s.hwnd_id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(hwnd));
            s.pid = pid;
            s.title_utf8 = std::move(title_utf8);
            s.class_utf8 = std::move(cls_utf8);
            s.bounds_px = {rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top};
            s.is_foreground = (hwnd == c->fg_hwnd);
            c->out.push_back(std::move(s));
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    return ctx.out;
}

void UiaInspector::CollectNodesForWindow(
    HWND hwnd,
    std::string_view class_utf8,
    core::PxRect logical_viewport,
    std::vector<core::RawUiaNode>& out_raw,
    std::vector<win32::ComPtr<IUIAutomationElement>>& out_elements) const {
    if (!uia_ || hwnd == nullptr || IsPureCanvasWindowClass(class_utf8)) {
        return;
    }
    // Skip hung or loading windows immediately so `ElementFromHandle` (`WM_GETOBJECT`) never stalls (`S-W01`).
    if (!win32::IsWindowResponsive(hwnd, 80U)) {
        return;
    }

    win32::ComPtr<IUIAutomationElement> root;
    if (FAILED(uia_->ElementFromHandle(hwnd, &root)) || !root) {
        return;
    }

    win32::ComPtr<IUIAutomationCondition> true_cond;
    if (FAILED(uia_->CreateTrueCondition(&true_cond)) || !true_cond) {
        return;
    }

    win32::ComPtr<IUIAutomationElementArray> all;
    if (FAILED(root->FindAll(TreeScope_Descendants, true_cond.Get(), &all)) || !all) {
        return;
    }

    int count = 0;
    (void)all->get_Length(&count);
    const int limit = std::min(count, 1200);

    for (int i = 0; i < limit; ++i) {
        win32::ComPtr<IUIAutomationElement> el;
        if (FAILED(all->GetElement(i, &el)) || !el) {
            continue;
        }

        BOOL offscreen = FALSE;
        (void)el->get_CurrentIsOffscreen(&offscreen);
        if (offscreen) {
            continue;
        }

        RECT brc{};
        if (FAILED(el->get_CurrentBoundingRectangle(&brc))) {
            continue;
        }
        if ((brc.right - brc.left) < 2 || (brc.bottom - brc.top) < 2) {
            continue;
        }

        const core::PxRect logical_bounds{
            brc.left - logical_viewport.x,
            brc.top - logical_viewport.y,
            brc.right - brc.left,
            brc.bottom - brc.top,
        };
        const core::PxPoint center = logical_bounds.Center();
        if (center.x < 0 || center.y < 0 ||
            center.x >= logical_viewport.width || center.y >= logical_viewport.height) {
            continue;
        }

        CONTROLTYPEID ctype = 0;
        (void)el->get_CurrentControlType(&ctype);

        BOOL enabled = TRUE;
        (void)el->get_CurrentIsEnabled(&enabled);

        std::string name_utf8;
        if (BSTR raw_name = nullptr; SUCCEEDED(el->get_CurrentName(&raw_name)) && raw_name != nullptr) {
            win32::UniqueBstr bname(raw_name);
            name_utf8 = win32::WideToUtf8(bname.get());
        }

        std::string auto_id_utf8;
        if (BSTR raw_id = nullptr; SUCCEEDED(el->get_CurrentAutomationId(&raw_id)) && raw_id != nullptr) {
            win32::UniqueBstr bid(raw_id);
            auto_id_utf8 = win32::WideToUtf8(bid.get());
        }

        std::string val_utf8;
        win32::ComPtr<IUIAutomationValuePattern> val_pat;
        if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&val_pat))) && val_pat) {
            BSTR raw_val = nullptr;
            if (SUCCEEDED(val_pat->get_CurrentValue(&raw_val)) && raw_val != nullptr) {
                win32::UniqueBstr bval(raw_val);
                val_utf8 = win32::WideToUtf8(bval.get());
            }
        }

        const std::uint64_t slot_handle = static_cast<std::uint64_t>(out_elements.size() + 1U);
        out_elements.push_back(el);

        core::RawUiaNode rn{};
        rn.runtime_handle = slot_handle;
        rn.depth = 1;
        rn.control_type = ControlTypeName(ctype);
        rn.name_utf8 = std::move(name_utf8);
        rn.value_utf8 = std::move(val_utf8);
        rn.automation_id = std::move(auto_id_utf8);
        rn.bounds_px = logical_bounds;
        rn.is_enabled = (enabled != FALSE);
        rn.is_offscreen = false;
        rn.is_interactive = IsInteractiveControlType(ctype);
        out_raw.push_back(std::move(rn));
    }
}

std::vector<core::AnchoredUiaElement> UiaInspector::CollectAndAnchor(
    std::span<const core::AgentWindowSummary> physical_windows,
    core::PxRect logical_viewport,
    std::size_t max_elements) {
    std::vector<core::RawUiaNode> raw_nodes;
    std::vector<win32::ComPtr<IUIAutomationElement>> raw_elems;
    const std::size_t win_limit = std::min<std::size_t>(physical_windows.size(), 6U);
    for (std::size_t i = 0; i < win_limit; ++i) {
        HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(physical_windows[i].hwnd_id));
        CollectNodesForWindow(hwnd, physical_windows[i].class_utf8, logical_viewport, raw_nodes, raw_elems);
    }

    last_anchors_ = core::AgentSeatModel::PruneAndAnchorUiaTree(raw_nodes, max_elements);
    last_anchor_elements_.clear();
    last_anchor_elements_.reserve(last_anchors_.size());
    for (const auto& a : last_anchors_) {
        if (a.runtime_handle >= 1U && a.runtime_handle <= raw_elems.size()) {
            last_anchor_elements_.push_back(raw_elems[static_cast<std::size_t>(a.runtime_handle - 1U)]);
        } else {
            last_anchor_elements_.emplace_back();
        }
    }
    return last_anchors_;
}

UiaActOutcome UiaInspector::TryActElement(
    std::int64_t element_id,
    std::string_view action,
    std::string_view value_utf8) {
    UiaActOutcome out{};
    if (element_id < 1 || static_cast<std::size_t>(element_id) > last_anchors_.size()) {
        out.summary_text = std::format("Invalid element_id #{}; run desktop_observe first.", element_id);
        return out;
    }

    out.valid_id = true;
    const auto idx = static_cast<std::size_t>(element_id - 1);
    const auto& anchor = last_anchors_[idx];
    win32::ComPtr<IUIAutomationElement> el = last_anchor_elements_[idx];
    out.target_logical_center = anchor.bounds_px.Center();

    bool handled = false;
    if (el) {
        if (action == "focus") {
            handled = SUCCEEDED(el->SetFocus());
        } else if (action == "set_value") {
            win32::ComPtr<IUIAutomationValuePattern> vp;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&vp))) && vp) {
                win32::UniqueBstr bval(SysAllocString(win32::Utf8ToWide(value_utf8).c_str()));
                if (bval) {
                    handled = SUCCEEDED(vp->SetValue(bval.get()));
                }
            }
            if (!handled) {
                out.fallback_mouse_op = "click";
                out.fallback_type_value = true;
                out.fallback_text_utf8.assign(value_utf8);
            }
        } else if (action == "toggle") {
            win32::ComPtr<IUIAutomationTogglePattern> tp;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TogglePatternId, IID_PPV_ARGS(&tp))) && tp) {
                handled = SUCCEEDED(tp->Toggle());
            }
        } else if (action == "scroll_down" || action == "scroll_up") {
            win32::ComPtr<IUIAutomationScrollPattern> sp;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ScrollPatternId, IID_PPV_ARGS(&sp))) && sp) {
                handled = SUCCEEDED(sp->Scroll(
                    ScrollAmount_NoAmount,
                    action == "scroll_down" ? ScrollAmount_LargeIncrement : ScrollAmount_LargeDecrement));
            }
            if (!handled) {
                out.fallback_mouse_op = "wheel";
                out.fallback_wheel_delta = (action == "scroll_down") ? -120 : 120;
            }
        } else if (action == "click") {
            win32::ComPtr<IUIAutomationInvokePattern> ip;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(&ip))) && ip) {
                handled = SUCCEEDED(ip->Invoke());
            } else {
                win32::ComPtr<IUIAutomationSelectionItemPattern> sip;
                if (SUCCEEDED(el->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_PPV_ARGS(&sip))) && sip) {
                    handled = SUCCEEDED(sip->Select());
                }
            }
        }
    }

    if (!handled && out.fallback_mouse_op.empty()) {
        out.fallback_mouse_op.assign(action);
    }
    out.handled_by_uia = handled;
    out.summary_text = std::format(
        "Executed '{}' on [#{}] ({} \"{}\").",
        action,
        element_id,
        anchor.control_type,
        anchor.name_utf8);
    return out;
}

} // namespace isodesk::worker
