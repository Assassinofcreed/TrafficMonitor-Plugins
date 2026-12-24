#include "pch.h"
#include "ClaudeUsagePlugin.h"

namespace
{
unsigned long g_label_text_color{ RGB(255, 255, 255) };
unsigned long g_value_text_color{ RGB(255, 255, 255) };

struct DrawColors
{
    COLORREF accent{};
    COLORREF track{};
    COLORREF border{};
    COLORREF text{};
};

DrawColors GetDrawColors(ClaudeUsageWindow window, bool dark_mode)
{
    if (window == ClaudeUsageWindow::Rolling5Hours)
    {
        return dark_mode
            ? DrawColors{ RGB(78, 143, 255), RGB(36, 48, 68), RGB(56, 76, 110), RGB(226, 232, 242) }
            : DrawColors{ RGB(24, 92, 204), RGB(224, 233, 246), RGB(166, 184, 208), RGB(52, 60, 74) };
    }

    return dark_mode
        ? DrawColors{ RGB(108, 140, 184), RGB(40, 48, 60), RGB(66, 80, 98), RGB(220, 228, 240) }
        : DrawColors{ RGB(92, 122, 160), RGB(226, 232, 240), RGB(170, 182, 196), RGB(54, 62, 76) };
}

int MeasureTextWidth(CDC* pDC, const wchar_t* text)
{
    if (pDC == nullptr || text == nullptr || *text == L'\0')
        return 0;

    return pDC->GetTextExtent(text).cx;
}

float GetUsageRatio(const CClaudeUsageData::Metric& metric)
{
    if (!metric.available)
        return 0.0f;

    if (metric.percentage <= 0.0)
        return 0.0f;

    if (metric.percentage >= 100.0)
        return 1.0f;

    return static_cast<float>(metric.percentage / 100.0);
}

float GetUsageRatio(const CCodexUsageData::Metric& metric)
{
    if (!metric.available)
        return 0.0f;

    if (metric.percentage <= 0.0)
        return 0.0f;

    if (metric.percentage >= 100.0)
        return 1.0f;

    return static_cast<float>(metric.percentage / 100.0);
}

DrawColors GetCodexDrawColors(CodexUsageWindow window, bool dark_mode)
{
    if (window == CodexUsageWindow::LunaReserve)
    {
        return dark_mode
            ? DrawColors{ RGB(255, 208, 66), RGB(77, 66, 34), RGB(108, 91, 40), RGB(244, 237, 215) }
            : DrawColors{ RGB(205, 151, 20), RGB(245, 235, 201), RGB(207, 184, 115), RGB(70, 58, 31) };
    }

    return dark_mode
        ? DrawColors{ RGB(238, 238, 238), RGB(74, 74, 74), RGB(94, 94, 94), RGB(238, 238, 238) }
        : DrawColors{ RGB(64, 64, 64), RGB(212, 212, 212), RGB(176, 176, 176), RGB(50, 50, 50) };
}

void DrawUsageItemBar(
    CDC* pDC,
    const DrawColors& colors,
    const wchar_t* label_text,
    const wchar_t* value_text,
    const wchar_t* value_sample_text,
    bool available,
    float ratio,
    int bar_min_width,
    int x,
    int y,
    int w,
    int h)
{
    if (pDC == nullptr || label_text == nullptr || value_text == nullptr || value_sample_text == nullptr || w <= 0 || h <= 0)
        return;

    const int padding = 4;
    const int gap = 6;
    const int accent_width = 3;
    const int bar_height = (h >= 16 ? 6 : 4);

    const int label_width = MeasureTextWidth(pDC, label_text);
    const int value_width = max(MeasureTextWidth(pDC, value_text), MeasureTextWidth(pDC, value_sample_text));

    CRect rect(x, y, x + w, y + h);
    CRect accent_rect(rect.left + padding, rect.top + 2, rect.left + padding + accent_width, rect.bottom - 2);
    pDC->FillSolidRect(accent_rect, colors.accent);

    int content_left = accent_rect.right + gap;
    int content_right = rect.right - padding;
    int value_left = content_right - value_width;
    int bar_left = content_left + label_width + gap;
    int bar_right = value_left - gap;

    if (bar_right - bar_left < bar_min_width)
    {
        const int shortage = bar_min_width - (bar_right - bar_left);
        const int trim_label = shortage / 2;
        content_left += trim_label;
        value_left += shortage - trim_label;
        bar_left = content_left + label_width + gap;
        bar_right = value_left - gap;
    }

    if (bar_right <= bar_left)
        bar_right = bar_left + bar_min_width;

    const int center_y = rect.top + (h / 2);
    const int bar_top = center_y - (bar_height / 2);
    const int bar_bottom = bar_top + bar_height;
    CRect bar_rect(bar_left, bar_top, bar_right, bar_bottom);
    CRect bar_fill_rect = bar_rect;

    bar_fill_rect.right = bar_fill_rect.left + static_cast<int>((bar_fill_rect.Width() * ratio) + 0.5f);
    pDC->FillSolidRect(bar_rect, colors.track);
    if (bar_fill_rect.Width() > 0)
        pDC->FillSolidRect(bar_fill_rect, colors.accent);
    CBrush border_brush;
    border_brush.CreateSolidBrush(colors.border);
    pDC->FrameRect(&bar_rect, &border_brush);

    const int old_bk_mode = pDC->SetBkMode(TRANSPARENT);
    const COLORREF old_text_color = pDC->GetTextColor();

    CRect label_rect(content_left, rect.top, bar_left - gap, rect.bottom);
    CRect value_rect(value_left, rect.top, rect.right - padding, rect.bottom);

    pDC->SetTextColor(colors.text);
    pDC->DrawTextW(label_text, -1, &label_rect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    pDC->SetTextColor(available ? colors.text : colors.border);
    pDC->DrawTextW(value_text, -1, &value_rect, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    pDC->SetTextColor(old_text_color);
    pDC->SetBkMode(old_bk_mode);
}
}
void DrawUsageItemBarWithReset(
    CDC* pDC,
    const DrawColors& colors,
    const wchar_t* label_text,
    const wchar_t* value_text,
    const wchar_t* value_sample_text,
    const wchar_t* reset_text,
    const wchar_t* reset_sample_text,
    bool available,
    float ratio,
    int bar_min_width,
    int x,
    int y,
    int w,
    int h)
{
    if (pDC == nullptr || label_text == nullptr || value_text == nullptr || value_sample_text == nullptr || reset_text == nullptr || reset_sample_text == nullptr || w <= 0 || h <= 0)
        return;
    const int padding = 4;
    const int gap = 6;
    const int reset_gap = 8;
    const int accent_width = 3;
    const int bar_height = (h >= 16 ? 6 : 4);
    const int label_width = MeasureTextWidth(pDC, label_text);
    const int value_width = max(MeasureTextWidth(pDC, value_text), MeasureTextWidth(pDC, value_sample_text));
    const int reset_width = max(MeasureTextWidth(pDC, reset_text), MeasureTextWidth(pDC, reset_sample_text));
    CRect rect(x, y, x + w, y + h);
    CRect accent_rect(rect.left + padding, rect.top + 2, rect.left + padding + accent_width, rect.bottom - 2);
    pDC->FillSolidRect(accent_rect, colors.accent);
    int content_left = accent_rect.right + gap;
    const int content_right = rect.right - padding;
    const int reset_left = content_right - reset_width;
    const int value_right = reset_left - reset_gap;
    int value_left = value_right - value_width;
    int bar_left = content_left + label_width + gap;
    int bar_right = value_left - gap;
    if (bar_right - bar_left < bar_min_width)
    {
        const int shortage = bar_min_width - (bar_right - bar_left);
        const int trim_label = shortage / 2;
        content_left += trim_label;
        value_left += shortage - trim_label;
        bar_left = content_left + label_width + gap;
        bar_right = value_left - gap;
    }
    if (bar_right <= bar_left)
        bar_right = bar_left + bar_min_width;
    const int center_y = rect.top + (h / 2);
    const int bar_top = center_y - (bar_height / 2);
    const int bar_bottom = bar_top + bar_height;
    CRect bar_rect(bar_left, bar_top, bar_right, bar_bottom);
    CRect bar_fill_rect = bar_rect;
    bar_fill_rect.right = bar_fill_rect.left + static_cast<int>((bar_fill_rect.Width() * ratio) + 0.5f);
    pDC->FillSolidRect(bar_rect, colors.track);
    if (bar_fill_rect.Width() > 0)
        pDC->FillSolidRect(bar_fill_rect, colors.accent);
    CBrush border_brush;
    border_brush.CreateSolidBrush(colors.border);
    pDC->FrameRect(&bar_rect, &border_brush);
    const int old_bk_mode = pDC->SetBkMode(TRANSPARENT);
    const COLORREF old_text_color = pDC->GetTextColor();
    CRect label_rect(content_left, rect.top, bar_left - gap, rect.bottom);
    CRect value_rect(value_left, rect.top, value_right, rect.bottom);
    CRect reset_rect(reset_left, rect.top, content_right, rect.bottom);
    pDC->SetTextColor(colors.text);
    pDC->DrawTextW(label_text, -1, &label_rect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    pDC->SetTextColor(available ? colors.text : colors.border);
    pDC->DrawTextW(value_text, -1, &value_rect, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    pDC->SetTextColor(colors.text);
    pDC->DrawTextW(reset_text, -1, &reset_rect, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    pDC->SetTextColor(old_text_color);
    pDC->SetBkMode(old_bk_mode);
}

CClaudeUsageItem::CClaudeUsageItem(ClaudeUsageWindow window)
    : m_window(window)
{
}

const wchar_t* CClaudeUsageItem::GetItemName() const
{
    return (m_window == ClaudeUsageWindow::Rolling5Hours ? L"Claude 5h" : L"Claude 7d");
}

const wchar_t* CClaudeUsageItem::GetItemId() const
{
    return (m_window == ClaudeUsageWindow::Rolling5Hours ? L"ClaudeUsage5Hours" : L"ClaudeUsage7Days");
}

const wchar_t* CClaudeUsageItem::GetItemLableText() const
{
    return (m_window == ClaudeUsageWindow::Rolling5Hours ? L"C5h" : L"C7d");
}

const wchar_t* CClaudeUsageItem::GetItemValueText() const
{
    m_value_text_cache = g_claude_usage_data.GetValueText(m_window);
    return m_value_text_cache.c_str();
}

const wchar_t* CClaudeUsageItem::GetItemValueSampleText() const
{
    return L"99.9%";
}

bool CClaudeUsageItem::IsCustomDraw() const
{
    return true;
}

int CClaudeUsageItem::GetItemWidth() const
{
    return 96;
}

int CClaudeUsageItem::GetItemWidthEx(void* hDC) const
{
    CDC* pDC = CDC::FromHandle(static_cast<HDC>(hDC));
    if (pDC == nullptr)
        return GetItemWidth();

    const int padding = 4;
    const int gap = 6;
    const int bar_min_width = 36;
    const int label_width = MeasureTextWidth(pDC, GetItemLableText());
    const int value_width = MeasureTextWidth(pDC, GetItemValueSampleText());
    return padding * 2 + 4 + label_width + gap + bar_min_width + gap + value_width;
}

void CClaudeUsageItem::DrawItem(void* hDC, int x, int y, int w, int h, bool dark_mode)
{
    CDC* pDC = CDC::FromHandle(static_cast<HDC>(hDC));
    if (pDC == nullptr || w <= 0 || h <= 0)
        return;

    const DrawColors colors = GetDrawColors(m_window, dark_mode);
    const CClaudeUsageData::Metric metric = g_claude_usage_data.GetMetric(m_window);
    const std::wstring value_text = g_claude_usage_data.GetValueText(m_window);
    DrawUsageItemBar(pDC, colors, GetItemLableText(), value_text.c_str(), GetItemValueSampleText(), metric.available, GetUsageRatio(metric), 36, x, y, w, h);
}

CCodexUsageItem::CCodexUsageItem(CodexUsageWindow window)
    : m_window(window)
{
}

namespace
{
bool IsCodexLunaReserveMode(const CCodexUsageData::Snapshot& snapshot)
{
    return snapshot.luna_reserve.available &&
        (!snapshot.rolling_5h.available || snapshot.rolling_5h.percentage <= 0.0);
}

bool IsCodexWeeklyOnlyMode(const CCodexUsageData::Snapshot& snapshot)
{
    return !IsCodexLunaReserveMode(snapshot) && !snapshot.rolling_5h.available && snapshot.rolling_7d.available;
}

bool IsCodexGptReserveOnlyMode(const CCodexUsageData::Snapshot& snapshot)
{
    return !snapshot.rolling_5h.available && !snapshot.rolling_7d.available &&
        !snapshot.luna_reserve.available && snapshot.gpt_reserve.available;
}

bool IsCodexSingleItemMode(const CCodexUsageData::Snapshot& snapshot)
{
    return IsCodexLunaReserveMode(snapshot) || IsCodexWeeklyOnlyMode(snapshot) || IsCodexGptReserveOnlyMode(snapshot);
}

bool IsCodexSingleItemMode()
{
    return IsCodexSingleItemMode(g_codex_usage_data.GetDisplaySnapshot());
}

CodexUsageWindow GetCodexDisplayWindow(CodexUsageWindow configured_window, const CCodexUsageData::Snapshot& snapshot)
{
    if (IsCodexLunaReserveMode(snapshot))
        return CodexUsageWindow::LunaReserve;
    if (IsCodexWeeklyOnlyMode(snapshot))
        return CodexUsageWindow::Rolling7Days;
    if (IsCodexGptReserveOnlyMode(snapshot))
        return CodexUsageWindow::GptReserve;
    return configured_window;
}

CodexUsageWindow GetCodexDisplayWindow(CodexUsageWindow configured_window)
{
    return GetCodexDisplayWindow(configured_window, g_codex_usage_data.GetDisplaySnapshot());
}

const CCodexUsageData::Metric& DisplayMetric(const CCodexUsageData::Snapshot& snapshot, CodexUsageWindow window)
{
    switch (window)
    {
    case CodexUsageWindow::Rolling5Hours: return snapshot.rolling_5h;
    case CodexUsageWindow::Rolling7Days: return snapshot.rolling_7d;
    case CodexUsageWindow::LunaReserve: return snapshot.luna_reserve;
    case CodexUsageWindow::GptReserve: return snapshot.gpt_reserve;
    }
    return snapshot.rolling_5h;
}

const std::wstring& DisplayValue(const CCodexUsageData::Snapshot& snapshot, CodexUsageWindow window, bool reset)
{
    switch (window)
    {
    case CodexUsageWindow::Rolling5Hours: return reset ? snapshot.reset_5h_text : snapshot.value_5h_text;
    case CodexUsageWindow::Rolling7Days: return reset ? snapshot.reset_7d_text : snapshot.value_7d_text;
    case CodexUsageWindow::LunaReserve: return reset ? snapshot.reset_luna_reserve_text : snapshot.value_luna_reserve_text;
    case CodexUsageWindow::GptReserve: return reset ? snapshot.reset_gpt_reserve_text : snapshot.value_gpt_reserve_text;
    }
    return snapshot.value_5h_text;
}

double BlockedBarRatio(const CCodexUsageData::Snapshot& snapshot, CodexUsageWindow window)
{
    if (window != CodexUsageWindow::Rolling5Hours || !snapshot.quota_estimate.available ||
        snapshot.quota_estimate.blocked_percent < 0.5)
        return 0.0;
    return max(0.0, min(1.0, snapshot.quota_estimate.blocked_percent / 100.0));
}

const wchar_t* GetCodexLabelText(CodexUsageWindow window)
{
    switch (window)
    {
    case CodexUsageWindow::Rolling5Hours:
        return L"X5h";
    case CodexUsageWindow::Rolling7Days:
        return L"X7d";
    case CodexUsageWindow::LunaReserve:
        return L"Luna";
    case CodexUsageWindow::GptReserve:
        return L"GPT";
    }
    return L"Codex";
}

const wchar_t* GetCodexResetSampleText(CodexUsageWindow window)
{
    if (window == CodexUsageWindow::Rolling5Hours)
        return L"00:00";
    if (window == CodexUsageWindow::LunaReserve)
        return L"12\u670831\u65e5 23:59";
    return L"12\u670831\u65e5";
}

const wchar_t* GetCodexBlockedSampleText(CodexUsageWindow window)
{
    return window == CodexUsageWindow::Rolling5Hours ? L"99.9%" : GetCodexResetSampleText(window);
}
}

const wchar_t* CCodexUsageItem::GetItemName() const
{
    switch (GetCodexDisplayWindow(m_window))
    {
    case CodexUsageWindow::Rolling5Hours:
        return L"Codex 5h";
    case CodexUsageWindow::Rolling7Days:
        return L"Codex 7d";
    case CodexUsageWindow::LunaReserve:
        return L"Luna Reserve";
    case CodexUsageWindow::GptReserve:
        return L"GPT Reserve";
    }
    return L"Codex";
}

const wchar_t* CCodexUsageItem::GetItemId() const
{
    return (m_window == CodexUsageWindow::Rolling5Hours ? L"CodexUsage5Hours" : L"CodexUsage7Days");
}

const wchar_t* CCodexUsageItem::GetItemLableText() const
{
    if (IsCodexSingleItemMode() && m_window == CodexUsageWindow::Rolling7Days)
        return L"";

    return GetCodexLabelText(GetCodexDisplayWindow(m_window));
}

const wchar_t* CCodexUsageItem::GetItemValueText() const
{
    const CodexUsageWindow display_window = GetCodexDisplayWindow(m_window);
    m_value_text_cache = g_codex_usage_data.GetValueText(display_window);
    return m_value_text_cache.c_str();
}

const wchar_t* CCodexUsageItem::GetItemValueSampleText() const
{
    return L"99.9%";
}

bool CCodexUsageItem::IsCustomDraw() const
{
    return true;
}

int CCodexUsageItem::GetItemWidth() const
{
    if (IsCodexSingleItemMode() && m_window == CodexUsageWindow::Rolling7Days)
        return 0;

    return (GetCodexDisplayWindow(m_window) == CodexUsageWindow::LunaReserve ? 244 : 210);
}

int CCodexUsageItem::GetItemWidthEx(void* hDC) const
{
    if (IsCodexSingleItemMode() && m_window == CodexUsageWindow::Rolling7Days)
        return 0;

    CDC* pDC = CDC::FromHandle(static_cast<HDC>(hDC));
    if (pDC == nullptr)
        return GetItemWidth();

    // Use a unified 4/6/8 spacing rhythm; GDI-only safety stays at the end.
    constexpr int label_bar_gap = 6;
    constexpr int bar_value_gap = 6;
    constexpr int value_reset_gap = 8;
    constexpr int text_slot_extra = 4;
    constexpr int measurement_safety = 8;
    constexpr int bar_width = 43;
    const CodexUsageWindow display_window = GetCodexDisplayWindow(m_window);
    const std::wstring label_text = std::wstring(L"| ") + GetCodexLabelText(display_window);
    const int label_slot_width = MeasureTextWidth(pDC, label_text.c_str()) + text_slot_extra;
    const int value_slot_width = MeasureTextWidth(pDC, GetItemValueSampleText()) + text_slot_extra;
    const int reset_slot_width = max(MeasureTextWidth(pDC, GetCodexResetSampleText(display_window)), MeasureTextWidth(pDC, GetCodexBlockedSampleText(display_window))) + text_slot_extra;
    return label_slot_width + label_bar_gap + bar_width + bar_value_gap + value_slot_width + value_reset_gap + reset_slot_width + measurement_safety;
}

void CCodexUsageItem::DrawItem(void* hDC, int x, int y, int w, int h, bool dark_mode)
{
    const auto snapshot = g_codex_usage_data.GetDisplaySnapshot();
    if (IsCodexSingleItemMode(snapshot) && m_window == CodexUsageWindow::Rolling7Days)
        return;

    CDC* pDC = CDC::FromHandle(static_cast<HDC>(hDC));
    if (pDC == nullptr || w <= 0 || h <= 0)
        return;

    const CodexUsageWindow display_window = GetCodexDisplayWindow(m_window, snapshot);
    const DrawColors colors = GetCodexDrawColors(display_window, dark_mode);
    const CCodexUsageData::Metric metric = DisplayMetric(snapshot, display_window);
    const std::wstring value_text = DisplayValue(snapshot, display_window, false);
    const bool show_blocked = display_window == CodexUsageWindow::Rolling5Hours && !snapshot.blocked_5h_text.empty();
    const std::wstring& reset_text = show_blocked ? snapshot.blocked_5h_text : DisplayValue(snapshot, display_window, true);
    const wchar_t* label_text = GetCodexLabelText(display_window);
    const std::wstring display_label = std::wstring(L"| ") + label_text;
    constexpr int label_bar_gap = 6;
    constexpr int bar_value_gap = 6;
    constexpr int value_reset_gap = 8;
    constexpr int text_slot_extra = 4;
    constexpr int bar_target_width = 43;
    const int bar_height = (h >= 16 ? 6 : 4);
    const int label_slot_width = MeasureTextWidth(pDC, display_label.c_str()) + text_slot_extra;
    const int value_slot_width = max(MeasureTextWidth(pDC, value_text.c_str()), MeasureTextWidth(pDC, GetItemValueSampleText())) + text_slot_extra;
    const int reset_slot_width = max(MeasureTextWidth(pDC, reset_text.c_str()), max(MeasureTextWidth(pDC, GetCodexResetSampleText(display_window)), MeasureTextWidth(pDC, GetCodexBlockedSampleText(display_window)))) + text_slot_extra;
    const int bar_left = x + label_slot_width + label_bar_gap;
    const int available_bar_width = max(0, x + w - bar_left - bar_value_gap - value_slot_width - value_reset_gap - reset_slot_width);
    const int bar_width = min(bar_target_width, available_bar_width);
    const int value_left = bar_left + bar_width + bar_value_gap;
    const int reset_left = value_left + value_slot_width + value_reset_gap;
    const int bar_top = y + (h / 2) - (bar_height / 2);
    const double fill_ratio = GetUsageRatio(metric);
    const double blocked_ratio = BlockedBarRatio(snapshot, display_window);
    const COLORREF blocked_color = dark_mode ? RGB(255, 90, 90) : RGB(220, 38, 38);
    CRect label_rect(x, y, x + label_slot_width, y + h);
    CRect value_rect(value_left, y, value_left + value_slot_width, y + h);
    CRect reset_rect(reset_left, y, reset_left + reset_slot_width, y + h);
    pDC->SetBkMode(TRANSPARENT); pDC->SetTextColor(g_label_text_color);
    pDC->DrawText(display_label.c_str(), &label_rect, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    if (HICON bar = m_rounded_bar.GetFractional(bar_width, bar_height, fill_ratio, blocked_ratio, colors.track, colors.accent, colors.border, blocked_color))
        ::DrawIconEx(pDC->GetSafeHdc(), bar_left, bar_top, bar, bar_width, bar_height, 0, nullptr, DI_NORMAL);
    pDC->SetTextColor(g_value_text_color); pDC->DrawText(value_text.c_str(), &value_rect, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    pDC->SetTextColor(show_blocked ? blocked_color : g_label_text_color); pDC->DrawText(reset_text.c_str(), &reset_rect, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
}

bool CCodexUsageItem::DrawItemEx(IPluginDrawer* pDrawer, int x, int y, int w, int h, bool dark_mode)
{
    if (pDrawer == nullptr || w <= 0 || h <= 0)
        return false;
    const auto snapshot = g_codex_usage_data.GetDisplaySnapshot();
    if (IsCodexSingleItemMode(snapshot) && m_window == CodexUsageWindow::Rolling7Days)
        return true;

    const CodexUsageWindow display_window = GetCodexDisplayWindow(m_window, snapshot);
    const DrawColors colors = GetCodexDrawColors(display_window, dark_mode);
    const CCodexUsageData::Metric metric = DisplayMetric(snapshot, display_window);
    const std::wstring value_text = DisplayValue(snapshot, display_window, false);
    const bool show_blocked = display_window == CodexUsageWindow::Rolling5Hours && !snapshot.blocked_5h_text.empty();
    const std::wstring& reset_text = show_blocked ? snapshot.blocked_5h_text : DisplayValue(snapshot, display_window, true);
    const wchar_t* label_text = GetCodexLabelText(display_window);

    auto text_width = [pDrawer](const wchar_t* text)
    {
        int width{};
        int height{};
        pDrawer->GetTextExtent(text, width, height);
        return width;
    };

    constexpr int label_bar_gap = 6;
    constexpr int bar_value_gap = 6;
    constexpr int value_reset_gap = 8;
    constexpr int text_slot_inset = 2;
    constexpr int text_slot_extra = 4;
    constexpr int bar_target_width = 43;
    const int bar_height = (h >= 16 ? 6 : 4);
    const std::wstring display_label = std::wstring(L"| ") + label_text;
    const int label_slot_width = text_width(display_label.c_str()) + text_slot_extra;
    const int value_slot_width = max(text_width(value_text.c_str()), text_width(GetItemValueSampleText())) + text_slot_extra;
    const int reset_slot_width = max(text_width(reset_text.c_str()), max(text_width(GetCodexResetSampleText(display_window)), text_width(GetCodexBlockedSampleText(display_window)))) + text_slot_extra;
    const int label_left = x;
    const int bar_left = label_left + label_slot_width + label_bar_gap;
    const int available_bar_width = max(0, x + w - bar_left - bar_value_gap - value_slot_width - value_reset_gap - reset_slot_width);
    const int bar_width = min(bar_target_width, available_bar_width);
    const int value_left = bar_left + bar_width + bar_value_gap;
    const int reset_left = value_left + value_slot_width + value_reset_gap;
    const int bar_top = y + (h / 2) - (bar_height / 2);
    const double fill_ratio = GetUsageRatio(metric);
    const double blocked_ratio = BlockedBarRatio(snapshot, display_window);
    const COLORREF blocked_color = dark_mode ? RGB(255, 90, 90) : RGB(220, 38, 38);
    pDrawer->DrawWindowText(label_left + text_slot_inset, y, label_slot_width - text_slot_inset, h, display_label.c_str(), g_label_text_color, IPluginDrawer::LEFT);
    if (HICON bar = m_rounded_bar.GetFractional(bar_width, bar_height, fill_ratio, blocked_ratio, colors.track, colors.accent, colors.border, blocked_color))
        pDrawer->DrawIcon(bar, bar_left, bar_top, bar_width, bar_height);
    pDrawer->DrawWindowText(value_left, y, value_slot_width - text_slot_inset, h, value_text.c_str(), g_value_text_color, IPluginDrawer::LEFT);
    pDrawer->DrawWindowText(reset_left + text_slot_inset, y, reset_slot_width - text_slot_inset, h, reset_text.c_str(), show_blocked ? blocked_color : g_label_text_color, IPluginDrawer::LEFT);
    return true;
}
CClaudeUsagePlugin& CClaudeUsagePlugin::Instance()
{
    static CClaudeUsagePlugin instance;
    return instance;
}

IPluginItem* CClaudeUsagePlugin::GetItem(int index)
{
    switch (index)
    {
    case 0:
        return &m_five_hour_item;
    case 1:
        return &m_seven_day_item;
    case 2:
        return &m_codex_five_hour_item;
    case 3:
        return &m_codex_seven_day_item;
    default:
        return nullptr;
    }
}

void CClaudeUsagePlugin::OnInitialize(ITrafficMonitor* pApp)
{
    (void)pApp;
    g_claude_usage_data.AutoStartBundledHelperIfNeeded();
}

void CClaudeUsagePlugin::DataRequired()
{
    g_claude_usage_data.RefreshIfNeeded();
    g_codex_usage_data.RefreshIfNeeded();
}

void CClaudeUsagePlugin::OnExtenedInfo(ExtendedInfoIndex index, const wchar_t* data)
{
    if (data == nullptr)
        return;

    const unsigned long color = wcstoul(data, nullptr, 10);
    if (index == EI_LABEL_TEXT_COLOR)
        g_label_text_color = color;
    else if (index == EI_VALUE_TEXT_COLOR)
        g_value_text_color = color;
}

const wchar_t* CClaudeUsagePlugin::GetInfo(PluginInfoIndex index)
{
    static std::wstring value;
    switch (index)
    {
    case TMI_NAME:
        value = L"AI Usage Limits";
        break;
    case TMI_DESCRIPTION:
        value = L"Shows Claude and Codex usage limit percentages.";
        break;
    case TMI_AUTHOR:
        value = L"bemaru";
        break;
    case TMI_COPYRIGHT:
        value = L"Copyright (C) 2026";
        break;
    case TMI_VERSION:
        value = L"0.3.13";
        break;
    case TMI_URL:
        value = L"https://github.com/bemaru/trafficmonitor-ai-usage-plugin";
        break;
    default:
        value.clear();
        break;
    }
    return value.c_str();
}

const wchar_t* CClaudeUsagePlugin::GetTooltipInfo()
{
    g_claude_usage_data.RefreshIfNeeded();
    g_codex_usage_data.RefreshIfNeeded();

    m_tooltip_text_cache = g_claude_usage_data.GetTooltipText();
    const std::wstring codex_tooltip = g_codex_usage_data.GetTooltipText();
    if (!m_tooltip_text_cache.empty() && !codex_tooltip.empty())
        m_tooltip_text_cache += L"\n\n";
    m_tooltip_text_cache += codex_tooltip;
    return m_tooltip_text_cache.c_str();
}

ITMPlugin* TMPluginGetInstance()
{
    AFX_MANAGE_STATE(AfxGetStaticModuleState());
    return &CClaudeUsagePlugin::Instance();
}







