#include <Windows.h>

#include <cwchar>
#include <iostream>

#include "PluginInterface.h"

namespace
{
using GetPluginInstance = ITMPlugin* (*)();

bool LooksLikeCapacity(const wchar_t* value)
{
    if (value == nullptr || value[0] == L'\0')
    {
        return false;
    }
    if (std::wcscmp(value, L"--") == 0)
    {
        return true;
    }
    return std::wcschr(value, L'/') == nullptr && std::wcschr(value, L' ') != nullptr;
}
} // namespace

int wmain(const int argc, wchar_t* argv[])
{
    if (argc != 2)
    {
        std::wcerr << L"Usage: DiskSpaceSmokeTest.exe <DiskSpace.dll>\n";
        return 2;
    }

    const HMODULE module = LoadLibraryW(argv[1]);
    if (module == nullptr)
    {
        std::wcerr << L"LoadLibrary failed: " << GetLastError() << L'\n';
        return 3;
    }

    const auto get_instance = reinterpret_cast<GetPluginInstance>(
        GetProcAddress(module, "TMPluginGetInstance"));
    if (get_instance == nullptr)
    {
        std::wcerr << L"TMPluginGetInstance export is missing.\n";
        FreeLibrary(module);
        return 4;
    }

    ITMPlugin* const plugin = get_instance();
    if (plugin == nullptr || plugin->GetAPIVersion() != 7)
    {
        std::wcerr << L"Unexpected plugin instance or API version.\n";
        FreeLibrary(module);
        return 5;
    }

    if (plugin->GetItem(-1) != nullptr || plugin->GetItem(2) != nullptr)
    {
        std::wcerr << L"GetItem bounds check failed.\n";
        FreeLibrary(module);
        return 6;
    }

    plugin->DataRequired();
    constexpr const wchar_t* expected_labels[]{L"C:", L"D:"};
    for (int index = 0; index < 2; ++index)
    {
        IPluginItem* const item = plugin->GetItem(index);
        if (item == nullptr || std::wcscmp(item->GetItemLableText(), expected_labels[index]) != 0 ||
            !LooksLikeCapacity(item->GetItemValueText()))
        {
            std::wcerr << L"Item " << index << L" validation failed.\n";
            FreeLibrary(module);
            return 7;
        }

        std::wcout << item->GetItemLableText() << L' ' << item->GetItemValueText() << L'\n';
    }

    FreeLibrary(module);
    return 0;
}

