// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.

#pragma once

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Microsoft.Terminal.Settings.Model.h>

namespace Microsoft::Terminal::NewTabMenu
{
    inline winrt::Windows::Foundation::Collections::IVector<winrt::Microsoft::Terminal::Settings::Model::NewTabMenuEntry> GroupDefaultProfiles(
        const winrt::Windows::Foundation::Collections::IVector<winrt::Microsoft::Terminal::Settings::Model::NewTabMenuEntry>& entries)
    {
        // Agent profiles were removed; render the configured entries as-is.
        return entries;
    }
}
