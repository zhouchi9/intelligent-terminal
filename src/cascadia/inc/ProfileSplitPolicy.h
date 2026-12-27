// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.

#pragma once

namespace Microsoft::Terminal::ProfileSplits
{
    namespace Model = winrt::Microsoft::Terminal::Settings::Model;

    struct Decision
    {
        bool duplicate{ false };
        bool unavailable{ false };
        Model::Profile target{ nullptr };
    };

    inline Decision Resolve(const Model::CascadiaSettings&,
                            const Model::Profile&,
                            const Model::INewContentArgs&)
    {
        // The configured default split profile was removed with the agent
        // settings; splits always proceed with their explicit arguments.
        return {};
    }
}
