#include <Windows.h>

#include <array>
#include <cwchar>
#include <string>

#include "PluginInterface.h"

namespace
{
constexpr std::size_t kDriveCount = 2;
constexpr std::array<wchar_t, kDriveCount> kDriveLetters{L'C', L'D'};

std::wstring FormatCapacity(const unsigned long long bytes)
{
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = kKiB * 1024.0;
    constexpr double kGiB = kMiB * 1024.0;
    constexpr double kTiB = kGiB * 1024.0;

    double value = static_cast<double>(bytes);
    const wchar_t* unit = L"B";

    if (value >= kTiB)
    {
        value /= kTiB;
        unit = L"TB";
    }
    else if (value >= kGiB)
    {
        value /= kGiB;
        unit = L"GB";
    }
    else if (value >= kMiB)
    {
        value /= kMiB;
        unit = L"MB";
    }
    else if (value >= kKiB)
    {
        value /= kKiB;
        unit = L"KB";
    }

    wchar_t buffer[32]{};
    if (unit[0] == L'B')
    {
        _snwprintf_s(buffer, _TRUNCATE, L"%llu B", bytes);
    }
    else
    {
        _snwprintf_s(buffer, _TRUNCATE, L"%.1f %ls", value, unit);
    }
    return buffer;
}

std::wstring QueryFreeSpace(const wchar_t drive_letter)
{
    const wchar_t root_path[]{drive_letter, L':', L'\\', L'\0'};
    ULARGE_INTEGER free_bytes_available{};

    if (!GetDiskFreeSpaceExW(root_path, &free_bytes_available, nullptr, nullptr))
    {
        return L"--";
    }

    return FormatCapacity(free_bytes_available.QuadPart);
}

class DiskSpaceItem final : public IPluginItem
{
public:
    DiskSpaceItem(const wchar_t drive_letter, const wchar_t* item_name, const wchar_t* item_id)
        : drive_letter_(drive_letter), item_name_(item_name), item_id_(item_id), label_{drive_letter, L':', L'\0'}
    {
    }

    const wchar_t* GetItemName() const override { return item_name_; }
    const wchar_t* GetItemId() const override { return item_id_; }
    const wchar_t* GetItemLableText() const override { return label_.data(); }
    const wchar_t* GetItemValueText() const override { return value_.c_str(); }
    const wchar_t* GetItemValueSampleText() const override { return L"9999.9 GB"; }

    void Refresh()
    {
        value_ = QueryFreeSpace(drive_letter_);
    }

private:
    wchar_t drive_letter_{};
    const wchar_t* item_name_{};
    const wchar_t* item_id_{};
    std::array<wchar_t, 3> label_{};
    std::wstring value_{L"--"};
};

class DiskSpacePlugin final : public ITMPlugin
{
public:
    DiskSpacePlugin()
        : items_{
              DiskSpaceItem{kDriveLetters[0], L"C盘剩余容量", L"disk_space.c.free"},
              DiskSpaceItem{kDriveLetters[1], L"D盘剩余容量", L"disk_space.d.free"}}
    {
    }

    IPluginItem* GetItem(const int index) override
    {
        if (index < 0 || index >= static_cast<int>(items_.size()))
        {
            return nullptr;
        }
        return &items_[static_cast<std::size_t>(index)];
    }

    void DataRequired() override
    {
        for (auto& item : items_)
        {
            item.Refresh();
        }
    }

    const wchar_t* GetInfo(const PluginInfoIndex index) override
    {
        switch (index)
        {
        case TMI_NAME:
            return L"磁盘剩余容量";
        case TMI_DESCRIPTION:
            return L"实时显示 C 盘和 D 盘的剩余容量，不显示总容量。";
        case TMI_AUTHOR:
            return L"TrafficMonitor Disk Space Plugin contributors";
        case TMI_COPYRIGHT:
            return L"Copyright (c) 2026";
        case TMI_VERSION:
            return L"1.0.0";
        case TMI_URL:
            return L"";
        default:
            return L"";
        }
    }

private:
    std::array<DiskSpaceItem, kDriveCount> items_;
};

DiskSpacePlugin g_plugin;
} // namespace

#if defined(_M_IX86)
#pragma comment(linker, "/EXPORT:TMPluginGetInstance=_TMPluginGetInstance")
#define TM_PLUGIN_EXPORT
#else
#define TM_PLUGIN_EXPORT __declspec(dllexport)
#endif

extern "C" TM_PLUGIN_EXPORT ITMPlugin* TMPluginGetInstance()
{
    return &g_plugin;
}

#undef TM_PLUGIN_EXPORT

