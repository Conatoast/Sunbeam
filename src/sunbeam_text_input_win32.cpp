/**
 * @file src/sunbeam_text_input_win32.cpp
 * @brief Windows GetGUIThreadInfo and UI Automation text-input probe backend for sunbeam_text_input.
 */

// local includes
#include "sunbeam_text_input_internal.h"

#ifdef _WIN32
  // system includes
  #include <objbase.h>
  #include <uiautomation.h>
  #include <windows.h>

namespace sunbeam::text_input::detail {
  namespace {
    bool query_uia_focused(
      IUIAutomation *uia,
      int display_height,
      bool &out_editable,
      bool &out_is_document,
      bool &out_has_rect,
      RECT &out_rect,
      int &out_y
    ) {
      out_editable = false;
      out_is_document = false;
      out_has_rect = false;
      out_rect = {};
      if (!uia) {
        return false;
      }

      IUIAutomationElement *elem = nullptr;
      if (FAILED(uia->GetFocusedElement(&elem)) || !elem) {
        return false;
      }

      BOOL is_enabled = TRUE;
      if (SUCCEEDED(elem->get_CurrentIsEnabled(&is_enabled)) && !is_enabled) {
        elem->Release();
        return true;
      }

      CONTROLTYPEID ctrl_type = 0;
      const bool has_ctrl_type = SUCCEEDED(elem->get_CurrentControlType(&ctrl_type));

      bool editable = false;
      VARIANT var;
      VariantInit(&var);

  #ifdef UIA_IsTextEditPatternAvailablePropertyId
      if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_IsTextEditPatternAvailablePropertyId, &var)) && var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
        editable = true;
      }
      VariantClear(&var);
  #endif

      if (!editable && has_ctrl_type) {
        if (ctrl_type == UIA_EditControlTypeId || ctrl_type == UIA_DocumentControlTypeId) {
          bool read_only = false;
          if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_ValueIsReadOnlyPropertyId, &var)) && var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
            read_only = true;
          }
          VariantClear(&var);
          editable = !read_only;
        }
      }

      if (!editable) {
        bool has_value = false;
        if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_IsValuePatternAvailablePropertyId, &var)) && var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
          has_value = true;
        }
        VariantClear(&var);

        bool has_text = false;
        if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_IsTextPatternAvailablePropertyId, &var)) && var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
          has_text = true;
        }
        VariantClear(&var);

        if (has_value && has_text) {
          bool read_only = false;
          if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_ValueIsReadOnlyPropertyId, &var)) && var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
            read_only = true;
          }
          VariantClear(&var);
          editable = !read_only;
        }
      }

      out_editable = editable;
      if (editable) {
        RECT rect {};
        rect_t r {};
        if (SUCCEEDED(elem->get_CurrentBoundingRectangle(&rect)) && rect.bottom > rect.top) {
          out_has_rect = true;
          out_rect = rect;
          out_y = static_cast<int>((rect.top + rect.bottom) / 2);
          r = {
            static_cast<int>(rect.left),
            static_cast<int>(rect.top),
            static_cast<int>(rect.right - rect.left),
            static_cast<int>(rect.bottom - rect.top)
          };
        }
        const bool is_doc_role = has_ctrl_type && ctrl_type == UIA_DocumentControlTypeId;
        const bool is_password = false;
        out_is_document = classify_document_editor(
          is_doc_role,
          false,
          is_password,
          false,
          !is_doc_role && r.height >= 300,
          false,
          r,
          display_height
        );
      }

      elem->Release();
      return true;
    }
  }  // namespace

  struct win32_prober_t::impl_t {
    bool com_initialized = false;
    IUIAutomation *uia = nullptr;

    impl_t() {
      const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
      com_initialized = SUCCEEDED(hr);
      if (com_initialized || hr == RPC_E_CHANGED_MODE) {
        CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_IUIAutomation, reinterpret_cast<void **>(&uia));
      }
    }

    ~impl_t() {
      if (uia) {
        uia->Release();
        uia = nullptr;
      }
      if (com_initialized) {
        CoUninitialize();
      }
    }
  };

  win32_prober_t::win32_prober_t():
      impl_(std::make_unique<impl_t>()) {
  }

  win32_prober_t::~win32_prober_t() = default;

  detection_result_t win32_prober_t::probe(int display_height) const {
    detection_result_t result;

    bool has_caret_pt = false;
    POINT caret_pt {};
    GUITHREADINFO gui {};
    gui.cbSize = sizeof(gui);
    if (GetGUIThreadInfo(0, &gui) && gui.hwndCaret) {
      if (gui.rcCaret.bottom > gui.rcCaret.top || gui.rcCaret.right > gui.rcCaret.left) {
        POINT pt {gui.rcCaret.left, (gui.rcCaret.top + gui.rcCaret.bottom) / 2};
        if (ClientToScreen(gui.hwndCaret, &pt)) {
          has_caret_pt = true;
          caret_pt = pt;
          result.active = true;
          result.has_caret_y = true;
          result.caret_y = static_cast<int>(pt.y);
        }
      }
    }

    bool uia_editable = false;
    bool uia_is_document = false;
    bool uia_has_rect = false;
    RECT uia_rect {};
    int uia_y = 0;
    const bool uia_queried = query_uia_focused(
      impl_ ? impl_->uia : nullptr,
      display_height,
      uia_editable,
      uia_is_document,
      uia_has_rect,
      uia_rect,
      uia_y
    );
    if (uia_queried && uia_editable) {
      result.active = true;
      result.document_editor = uia_is_document;
      if (!result.has_caret_y && uia_has_rect) {
        result.has_caret_y = true;
        result.caret_y = uia_y;
      }
    }

    CURSORINFO ci {};
    ci.cbSize = sizeof(ci);
    if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING)) {
      if (!result.active && !uia_queried && ci.hCursor == LoadCursor(nullptr, IDC_IBEAM)) {
        result.active = true;
      }
      if (result.active && !result.has_caret_y) {
        result.has_caret_y = true;
        result.caret_y = static_cast<int>(ci.ptScreenPos.y);
      }
      if (result.active && (uia_has_rect || has_caret_pt)) {
        const rect_t elem_r = uia_has_rect ? rect_t {
                                               static_cast<int>(uia_rect.left),
                                               static_cast<int>(uia_rect.top),
                                               static_cast<int>(uia_rect.right - uia_rect.left),
                                               static_cast<int>(uia_rect.bottom - uia_rect.top)
                                             } :
                                             rect_t {};
        const rect_t caret_r = has_caret_pt ? rect_t {static_cast<int>(caret_pt.x), static_cast<int>(caret_pt.y), 2, 16} : rect_t {};
        if (is_normal_sized_rect(elem_r)) {
          if (!is_point_near_rect(ci.ptScreenPos.x, ci.ptScreenPos.y, elem_r, 8)) {
            result.indirect_focus = true;
          }
        } else {
          const bool near_elem = elem_r.valid() && is_point_near_rect(ci.ptScreenPos.x, ci.ptScreenPos.y, elem_r, 32);
          const bool near_caret = caret_r.valid() && is_point_near_rect(ci.ptScreenPos.x, ci.ptScreenPos.y, caret_r, 48);
          if (!near_elem && !near_caret) {
            result.indirect_focus = true;
          }
        }
      }
      if (result.has_caret_y) {
        POINT pt {ci.ptScreenPos.x, static_cast<LONG>(result.caret_y)};
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi {};
        mi.cbSize = sizeof(mi);
        if (mon && GetMonitorInfo(mon, &mi)) {
          result.has_display_override = true;
          result.display_top_override = static_cast<int>(mi.rcMonitor.top);
          result.display_height_override = static_cast<int>(mi.rcMonitor.bottom - mi.rcMonitor.top);
        }
      }
    }

    return result;
  }
}  // namespace sunbeam::text_input::detail
#endif  // _WIN32
