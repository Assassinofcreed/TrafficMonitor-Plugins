#pragma once

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

// Cache one tiny alpha icon per item; both host drawing paths support DrawIcon.
// Coverage sampling smooths the corners even when the bar is only 4-6px tall.
class RoundedUsageBar
{
public:
    RoundedUsageBar() = default;
    ~RoundedUsageBar() { if (m_icon != nullptr) DestroyIcon(m_icon); }
    RoundedUsageBar(const RoundedUsageBar&) = delete;
    RoundedUsageBar& operator=(const RoundedUsageBar&) = delete;

    HICON Get(int width, int height, int fill_width, COLORREF track, COLORREF accent, COLORREF border,
        int usable_width = -1, COLORREF blocked_color = 0)
    {
        if (width <= 0 || height <= 0)
            return nullptr;
        const int bounded_fill = fill_width < 0 ? 0 : (fill_width > width ? width : fill_width);
        const int bounded_usable = usable_width < 0 ? bounded_fill
            : (usable_width > bounded_fill ? bounded_fill : usable_width);
        const int inner_width = width > 2 ? width - 2 : 0;
        const double inner_fill = (inner_width * bounded_fill + width / 2) / width;
        const double inner_blocked = inner_width * (bounded_fill - bounded_usable) / static_cast<double>(width);
        const int key_fill = fill_width;
        const int key_blocked = bounded_fill - bounded_usable;
        return GetCachedOrRender(width, height, false, key_fill, key_blocked, inner_fill, inner_blocked,
            track, accent, border, blocked_color);
    }

    // Floating-point segment rendering avoids double rounding across fill/usable widths.
    // When blocked_ratio > 0 and fill_ratio > 0, at least 1 inner pixel is reserved for red
    // so a positive displayed blocked percentage never disappears on a narrow taskbar bar.
    HICON GetFractional(int width, int height, double fill_ratio, double blocked_ratio,
        COLORREF track, COLORREF accent, COLORREF border, COLORREF blocked_color)
    {
        if (width <= 0 || height <= 0)
            return nullptr;
        const double safe_fill = std::isfinite(fill_ratio) ? fill_ratio : 0.0;
        const double clamped_fill = (std::max)(0.0, (std::min)(1.0, safe_fill));
        const double safe_blocked = std::isfinite(blocked_ratio) ? blocked_ratio : 0.0;
        const double clamped_blocked = (std::max)(0.0, (std::min)(clamped_fill, safe_blocked));
        const int inner_width = width > 2 ? width - 2 : 0;
        double inner_fill = inner_width * clamped_fill;
        double inner_blocked = inner_width * clamped_blocked;
        if (clamped_blocked > 0.0 && clamped_fill > 0.0 && inner_width > 0)
        {
            if (inner_fill < 1.0)
                inner_fill = 1.0;
            if (inner_blocked < 1.0)
                inner_blocked = (std::min)(inner_fill, 1.0);
        }
        const int key_fill = static_cast<int>(std::lround(clamped_fill * 10000.0));
        const int key_blocked = static_cast<int>(std::lround(clamped_blocked * 10000.0));
        return GetCachedOrRender(width, height, true, key_fill, key_blocked, inner_fill, inner_blocked,
            track, accent, border, blocked_color);
    }

private:
    HICON GetCachedOrRender(int width, int height, bool fractional, int key_fill, int key_blocked,
        double inner_fill, double inner_blocked,
        COLORREF track, COLORREF accent, COLORREF border, COLORREF blocked_color)
    {
        if (m_icon != nullptr && width == m_width && height == m_height &&
            fractional == m_fractional && key_fill == m_key_fill && key_blocked == m_key_blocked &&
            track == m_track && accent == m_accent && border == m_border && blocked_color == m_blocked_color)
        {
            return m_icon;
        }

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bitmap == nullptr)
            return nullptr;

        auto* pixels = static_cast<std::uint32_t*>(bits);
        const int inner_width = width > 2 ? width - 2 : 0;
        const int inner_height = height > 2 ? height - 2 : 0;
        constexpr int samples = 4;
        constexpr int sample_count = samples * samples;
        for (int y = 0; y < height; ++y)
        {
            for (int x = 0; x < width; ++x)
            {
                unsigned red = 0, green = 0, blue = 0, coverage = 0;
                for (int sy = 0; sy < samples; ++sy)
                {
                    for (int sx = 0; sx < samples; ++sx)
                    {
                        const double px = x + (sx + 0.5) / samples;
                        const double py = y + (sy + 0.5) / samples;
                        if (!Inside(px, py, 0, 0, width, height))
                            continue;
                        COLORREF color = border;
                        if (Inside(px, py, 1, 1, inner_width, inner_height))
                        {
                            // Clip once to the filled capsule. A straight color
                            // boundary avoids a gap or rounded seam between segments.
                            color = Inside(px, py, 1, 1, inner_fill, inner_height)
                                ? (px < 1.0 + inner_blocked ? blocked_color : accent)
                                : track;
                        }
                        red += GetRValue(color);
                        green += GetGValue(color);
                        blue += GetBValue(color);
                        ++coverage;
                    }
                }
                // DrawIconEx expects premultiplied BGRA for a 32-bit alpha icon.
                pixels[y * width + x] = ((coverage * 255 / sample_count) << 24) |
                    ((red / sample_count) << 16) | ((green / sample_count) << 8) | (blue / sample_count);
            }
        }
        const std::vector<unsigned char> mask_bits(((width + 15) / 16) * 2 * height, 0);
        HBITMAP mask = CreateBitmap(width, height, 1, 1, mask_bits.data());
        ICONINFO icon_info{};
        icon_info.fIcon = TRUE;
        icon_info.hbmColor = bitmap;
        icon_info.hbmMask = mask;
        HICON icon = mask != nullptr ? CreateIconIndirect(&icon_info) : nullptr;
        if (mask != nullptr) DeleteObject(mask);
        DeleteObject(bitmap);
        if (icon == nullptr)
            return nullptr;

        if (m_icon != nullptr) DestroyIcon(m_icon);
        m_icon = icon;
        m_width = width;
        m_height = height;
        m_fractional = fractional;
        m_key_fill = key_fill;
        m_key_blocked = key_blocked;
        m_blocked_color = blocked_color;
        m_track = track;
        m_accent = accent;
        m_border = border;
        return m_icon;
    }

    static bool Inside(double x, double y, int left, int top, double width, double height)
    {
        if (width <= 0.0 || height <= 0.0)
            return false;
        const double radius = (width < height ? width : height) / 2.0;
        double dx = std::abs(x - left - width / 2.0) - (width / 2.0 - radius);
        double dy = std::abs(y - top - height / 2.0) - (height / 2.0 - radius);
        if (dx < 0.0) dx = 0.0;
        if (dy < 0.0) dy = 0.0;
        return dx * dx + dy * dy <= radius * radius;
    }

    HICON m_icon{};
    bool m_fractional{};
    int m_width{}, m_height{}, m_key_fill{}, m_key_blocked{};
    COLORREF m_track{}, m_accent{}, m_border{}, m_blocked_color{};
};
