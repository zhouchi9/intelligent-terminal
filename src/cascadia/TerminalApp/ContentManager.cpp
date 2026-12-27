// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.

#include "pch.h"
#include "ContentManager.h"
#include "ContentManager.g.cpp"
#include "TerminalPage.h"

#include <wil/token_helpers.h>
#include <json/json.h>
#include <sstream>

#include "../../types/inc/utils.hpp"

using namespace winrt::Windows::ApplicationModel::DataTransfer;
using namespace winrt::Windows::UI::Xaml;
using namespace winrt::Windows::UI::Xaml::Controls;
using namespace winrt::Windows::UI::Core;
using namespace winrt::Windows::System;
using namespace winrt::Microsoft::Terminal;
using namespace winrt::Microsoft::Terminal::Control;
using namespace winrt::Microsoft::Terminal::Settings::Model;
using namespace winrt::Microsoft::Terminal::TerminalConnection;

namespace winrt::TerminalApp::implementation
{
    ControlInteractivity ContentManager::CreateCore(const Microsoft::Terminal::Control::IControlSettings& settings,
                                                    const IControlAppearance& unfocusedAppearance,
                                                    const TerminalConnection::ITerminalConnection& connection)
    {
        ControlInteractivity content{ settings, unfocusedAppearance, connection };
        content.Closed({ get_weak(), &ContentManager::_closedHandler });

        {
            std::lock_guard lock{ _mutex };
            auto& entry = _content.emplace(content.Id(), TerminalContent{ content }).first->second;
            if (connection)
            {
                entry.restoreConnection = winrt::make_weak(connection);
                if (const auto pending = _pendingCopilotResumeReceivers.find(connection.SessionId());
                    pending != _pendingCopilotResumeReceivers.end() && pending->second.connection.get() == connection)
                {
                    entry.copilotResumeReceiver = std::move(pending->second);
                    _pendingCopilotResumeReceivers.erase(pending);
                }
            }
        }
        // ControlCore delivers parsed output outside its terminal write lock.
        // This content-owned subscriber runs before any UI-thread dispatch and
        // remains attached when the same content moves between tabs/windows.
        content.Core().VtSequenceReceived([weakThis = get_weak(), id = content.Id()](const winrt::Windows::Foundation::IInspectable& sender, const winrt::hstring& sequence) {
            constexpr std::wstring_view prefix = L"osc:7577;";
            if (std::wstring_view{ sequence }.starts_with(prefix))
            {
                if (const auto manager = weakThis.get())
                {
                    if (const auto source = sender.try_as<ITerminalConnection>())
                    {
                        manager->ReceiveCopilotResumeReport(id, source, winrt::to_string(std::wstring_view{ sequence }.substr(prefix.size())));
                    }
                }
            }
        });

        return content;
    }

    ControlInteractivity ContentManager::TryLookupCore(uint64_t id)
    {
        std::lock_guard lock{ _mutex };
        const auto it = _content.find(id);
        return it != _content.end() ? it->second.core : ControlInteractivity{ nullptr };
    }

    bool ContentManager::TrackResumeDisposal(uint64_t contentId)
    {
        std::lock_guard lock{ _mutex };
        const auto found = _content.find(contentId);
        if (found == _content.end())
        {
            return false;
        }
        found->second.trackResumeDisposal = true;
        return true;
    }

    void ContentManager::RegisterCopilotResumeReports(const ITerminalConnection& connection, const winrt::hstring& providerId, std::string token)
    {
        if (providerId != L"copilot")
        {
            return; // No other provider admission rule is enabled.
        }
        std::lock_guard lock{ _mutex };
        CopilotResumeRegistration registration{ winrt::make_weak(connection), ::Microsoft::Terminal::CopilotResume::Receiver{ std::move(token) }, winrt::hstring{ providerId } };
        std::erase_if(_pendingCopilotResumeReceivers, [](const auto& entry) { return !entry.second.connection.get(); });
        _pendingCopilotResumeReceivers.insert_or_assign(connection.SessionId(), std::move(registration));
    }

    void ContentManager::ReceiveCopilotResumeReport(const uint64_t contentId, const ITerminalConnection& connection, const std::string_view report)
    {
        std::lock_guard lock{ _mutex };
        const auto found = _content.find(contentId);
        if (found == _content.end() || found->second.restoreConnection.get() != connection)
        {
            return;
        }
        // The ConPTY reader can deliver the first report before Start marks
        // the connection Connected. The registered lifetime is already fenced.
        const auto state = connection.State();
        if (state != ConnectionState::Connecting && state != ConnectionState::Connected)
        {
            return;
        }
        auto& content = found->second;
        if (!content.copilotResumeReceiver)
        {
            if (const auto pending = _pendingCopilotResumeReceivers.find(connection.SessionId());
                pending != _pendingCopilotResumeReceivers.end() && pending->second.connection.get() == connection)
            {
                content.copilotResumeReceiver = std::move(pending->second);
                _pendingCopilotResumeReceivers.erase(pending);
            }
        }
        if (!content.copilotResumeReceiver || content.copilotResumeReceiver->connection.get() != connection)
        {
            return;
        }
        (void)content.copilotResumeReceiver->receiver.Receive(report);
    }

    void ContentManager::UpdateKeepRunningTab(const winrt::TerminalApp::Tab& tab)
    {
        _CheckThread();
        std::erase_if(_keepRunningTabs, [](const auto& entry) {
            return !entry.second.get();
        });
        const auto impl = winrt::get_self<implementation::Tab>(tab);
        if (impl->KeepRunning() && impl->CanKeepRunning())
        {
            _keepRunningTabs.insert_or_assign(impl->StableId(), winrt::make_weak(tab));
        }
        else
        {
            const auto it = _keepRunningTabs.find(impl->StableId());
            if (it != _keepRunningTabs.end() && it->second.get() == tab)
            {
                _keepRunningTabs.erase(it);
            }
        }
        try
        {
            KeepRunningTabsChanged.raise(*this, nullptr);
        }
        CATCH_LOG()
    }

    bool ContentManager::IsPaneKeepRunning(const winrt::guid& paneId) const
    {
        _CheckThread();
        if (paneId == winrt::guid{})
        {
            return false;
        }
        for (const auto& [_, weakTab] : _keepRunningTabs)
        {
            if (const auto tab = weakTab.get())
            {
                const auto impl = winrt::get_self<implementation::Tab>(tab);
                if (const auto root = impl->GetRootPane();
                    impl->KeepRunning() && root && root->FindPaneBySessionId(paneId))
                {
                    return true;
                }
            }
        }
        return false;
    }

    void ContentManager::Detach(const Microsoft::Terminal::Control::TermControl& control)
    {
        const auto contentId{ control.ContentId() };
        if (const auto& content{ TryLookupCore(contentId) })
        {
            control.Detach();
        }
    }

    void ContentManager::_closedHandler(const winrt::Windows::Foundation::IInspectable& sender,
                                        const winrt::Windows::Foundation::IInspectable&)
    {
        if (const auto& content{ sender.try_as<winrt::Microsoft::Terminal::Control::ControlInteractivity>() })
        {
            const auto& contentId{ content.Id() };
            bool publishResumeDisposal = false;
            {
                std::lock_guard lock{ _mutex };
                if (const auto found = _content.find(contentId); found != _content.end())
                {
                    publishResumeDisposal = found->second.trackResumeDisposal;
                }
                _content.erase(contentId);
            }
            // Interactivity.Close is the final content retirement; detaching or
            // rolling back a prepared control never raises it. Erasure above
            // consumes the registration before publishing outside the lock.
            if (publishResumeDisposal)
            {
                try
                {
                    Json::Value event;
                    event["type"] = "event";
                    event["method"] = "pane_disposed";
                    event["params"]["resume_content_id"] = Json::UInt64{ contentId };
                    event["params"]["receiver_generation"] = Json::UInt64{ SharedWta::Instance().MasterGeneration() };
                    Json::StreamWriterBuilder writer;
                    writer["indentation"] = "";
                    DetachedSessionEvent.raise(*this, winrt::to_hstring(Json::writeString(writer, event)));
                }
                CATCH_LOG()
            }

        }
    }

    void ContentManager::_CheckThread() const
    {
        THROW_HR_IF(RPC_E_WRONG_THREAD, !_dispatcher || !_dispatcher.HasThreadAccess());
    }

    KeptWindowGeometry ContentManager::CaptureKeptWindowGeometry(const winrt::TerminalApp::TerminalPage& owner)
    {
        _CheckThread();
        THROW_HR_IF(E_INVALIDARG, !owner);
        KeptWindowGeometry geometry;
        geometry.bounds = { 0, 0, static_cast<float>(owner.ActualWidth()), static_cast<float>(owner.ActualHeight()) };
        geometry.captureOrdinal = ++_keptGeometryCaptureOrdinal;
        const auto request = winrt::make<LaunchPositionRequest>();
        winrt::get_self<TerminalPage>(owner)->RequestLaunchPosition.raise(owner, request);
        const auto position = request.Position();
        if (position.X && position.Y)
        {
            geometry.position = position;
        }
        return geometry;
    }

    void ContentManager::KeepTab(const winrt::TerminalApp::TerminalPage& owner, const winrt::TerminalApp::Tab& tab, const KeptWindowGeometry* geometry)
    {
        _CheckThread();
        THROW_HR_IF(E_INVALIDARG, !owner || !tab);
        const auto impl = winrt::get_self<Tab>(tab);
        const winrt::guid id{ impl->StableId() };
        THROW_HR_IF(E_ILLEGAL_METHOD_CALL, !impl->KeepRunning() || _keptGroups.contains(id));
        const auto snapshot = geometry ? *geometry : CaptureKeptWindowGeometry(owner);
        _keptGroups.emplace(id, KeptGroup{ owner, tab, snapshot, false, SharedWta::Instance().AcquireKeepRunningLease() });
        _NotifyKeptSessionsChanged();
    }

    bool ContentManager::IsKeptContent(const uint64_t contentId)
    {
        _CheckThread();
        for (const auto& [id, group] : _keptGroups)
        {
            const auto root = winrt::get_self<Tab>(group.tab)->GetRootPane();
            if (root && root->WalkTree([&](const auto& pane) -> std::shared_ptr<Pane> {
                    const auto control = pane->GetTerminalControl();
                    return control && control.ContentId() == contentId ? pane : nullptr;
                }))
            {
                return true;
            }
        }
        return false;
    }

    bool ContentManager::HasKeptSessions()
    {
        _CheckThread();
        return !_keptGroups.empty();
    }

    winrt::guid ContentManager::KeptGroupForPane(const winrt::guid& sessionId)
    {
        _CheckThread();
        if (sessionId != winrt::guid{})
        {
            for (const auto& [id, group] : _keptGroups)
            {
                const auto root = winrt::get_self<Tab>(group.tab)->GetRootPane();
                if (root && root->FindPaneBySessionId(sessionId))
                {
                    return id;
                }
            }
        }
        return {};
    }

    winrt::Windows::Foundation::Collections::IMapView<winrt::guid, winrt::hstring> ContentManager::KeptGroups()
    {
        _CheckThread();
        auto result = winrt::single_threaded_map<winrt::guid, winrt::hstring>();
        for (const auto& [id, group] : _keptGroups)
        {
            if (!group.restoring)
            {
                result.Insert(id, group.tab.Title());
            }
        }
        return result.GetView();
    }

    winrt::Windows::Foundation::Collections::IVectorView<winrt::TerminalApp::TerminalPage> ContentManager::KeptPages()
    {
        _CheckThread();
        std::vector<winrt::TerminalApp::TerminalPage> pages;
        for (const auto& [id, group] : _keptGroups)
        {
            if (std::ranges::find(pages, group.owner) == pages.end())
            {
                pages.emplace_back(group.owner);
            }
        }
        return winrt::single_threaded_vector(std::move(pages)).GetView();
    }

    winrt::Windows::Foundation::Collections::IVectorView<winrt::TerminalApp::Tab> ContentManager::KeptTabs(const winrt::TerminalApp::TerminalPage& owner)
    {
        _CheckThread();
        std::vector<winrt::TerminalApp::Tab> tabs;
        for (const auto& [id, group] : _keptGroups)
        {
            if (group.owner == owner)
            {
                tabs.emplace_back(group.tab);
            }
        }
        return winrt::single_threaded_vector(std::move(tabs)).GetView();
    }

    winrt::TerminalApp::TerminalPage ContentManager::KeptGroupOwner(const winrt::guid& groupId)
    {
        _CheckThread();
        const auto it = _keptGroups.find(groupId);
        return it == _keptGroups.end() ? nullptr : it->second.owner;
    }

    void ContentManager::MarkKeptGroupSelectedOnWindowClose(const winrt::TerminalApp::TerminalPage& owner, const winrt::guid& groupId)
    {
        _CheckThread();
        const auto it = _keptGroups.find(groupId);
        if (it != _keptGroups.end() && it->second.owner == owner && !it->second.restoring)
        {
            it->second.selectedOnWindowClose = true;
        }
    }

    bool ContentManager::WasKeptGroupSelectedOnWindowClose(const winrt::guid& groupId)
    {
        _CheckThread();
        const auto it = _keptGroups.find(groupId);
        return it != _keptGroups.end() && !it->second.restoring && it->second.selectedOnWindowClose;
    }

    winrt::Windows::Foundation::Collections::IVectorView<winrt::TerminalApp::IPaneContent> ContentManager::KeptPanes()
    {
        _CheckThread();
        std::vector<winrt::TerminalApp::IPaneContent> panes;
        for (const auto& [id, group] : _keptGroups)
        {
            if (!group.restoring)
            {
                winrt::get_self<Tab>(group.tab)->GetRootPane()->WalkTree([&](const auto& pane) {
                    if (auto content = pane->GetContent())
                    {
                        panes.emplace_back(std::move(content));
                    }
                });
            }
        }
        return winrt::single_threaded_vector(std::move(panes)).GetView();
    }

    winrt::TerminalApp::Tab ContentManager::BeginReattachKeptGroup(const winrt::guid& groupId)
    {
        _CheckThread();
        const auto it = _keptGroups.find(groupId);
        THROW_HR_IF(E_INVALIDARG, it == _keptGroups.end());
        THROW_HR_IF(E_ILLEGAL_METHOD_CALL, it->second.restoring);
        it->second.restoring = true;
        return it->second.tab;
    }

    winrt::Windows::Foundation::Rect ContentManager::KeptGroupBounds(const winrt::guid& groupId)
    {
        _CheckThread();
        const auto it = _keptGroups.find(groupId);
        THROW_HR_IF(E_INVALIDARG, it == _keptGroups.end());
        return it->second.geometry.bounds;
    }

    winrt::TerminalApp::WindowRequestedArgs ContentManager::KeptWindowRequest(const winrt::Windows::Foundation::Collections::IVectorView<winrt::guid>& groups)
    {
        _CheckThread();
        THROW_HR_IF(E_INVALIDARG, !groups || groups.Size() == 0);
        winrt::Windows::Foundation::Rect bounds{};
        const KeptWindowGeometry* newestPosition{};
        winrt::guid newestGroup{};
        for (const auto& groupId : groups)
        {
            const auto it = _keptGroups.find(groupId);
            THROW_HR_IF(E_INVALIDARG, it == _keptGroups.end());
            THROW_HR_IF(E_ILLEGAL_METHOD_CALL, it->second.restoring);
            const auto& saved = it->second.geometry;
            bounds.Width = std::max(bounds.Width, saved.bounds.Width);
            bounds.Height = std::max(bounds.Height, saved.bounds.Height);
            if (saved.position &&
                (!newestPosition || saved.captureOrdinal > newestPosition->captureOrdinal ||
                 (saved.captureOrdinal == newestPosition->captureOrdinal && groupId < newestGroup)))
            {
                newestPosition = &saved;
                newestGroup = groupId;
            }
        }
        winrt::TerminalApp::WindowRequestedArgs request{ winrt::hstring{}, winrt::hstring{}, bounds };
        request.KeptGroupIds(winrt::single_threaded_vector<winrt::guid>(wil::to_vector(groups)));
        if (newestPosition)
        {
            request.KeptLaunchPosition(newestPosition->position);
        }
        return request;
    }

    void ContentManager::CompleteKeptGroupReattach(const winrt::guid& groupId, const bool committed)
    {
        _CheckThread();
        const auto it = _keptGroups.find(groupId);
        THROW_HR_IF(E_INVALIDARG, it == _keptGroups.end() || !it->second.restoring);
        if (committed)
        {
            auto lease = std::move(it->second.lease);
            _keptGroups.erase(it);
            // Allow queued hook events to drain and the restored tab's helper
            // to acquire its lease before the last master reference disappears.
            lease.Retire();
        }
        else
        {
            it->second.restoring = false;
        }
        _NotifyKeptSessionsChanged();
    }

    void ContentManager::NotifyPaneWindowChanged(const winrt::guid& paneId, const uint64_t windowId)
    {
        _CheckThread();
        PaneWindowChanged.raise(paneId, windowId);
    }

    void ContentManager::DiscardKeptGroup(const winrt::guid& groupId)
    {
        _CheckThread();
        const auto it = _keptGroups.find(groupId);
        THROW_HR_IF(E_INVALIDARG, it == _keptGroups.end());
        THROW_HR_IF(E_ILLEGAL_METHOD_CALL, it->second.restoring);
        it->second.restoring = true;
        const auto owner = it->second.owner;
        const auto tab = it->second.tab;
        try
        {
            const auto page = winrt::get_self<TerminalPage>(owner);
            const auto impl = winrt::get_self<Tab>(tab);
            page->_NotifyPanesClosing(impl->GetRootPane());
        }
        CATCH_LOG()
        auto group = std::move(_keptGroups.at(groupId));
        _keptGroups.erase(groupId);
        _keepRunningTabs.erase(winrt::get_self<Tab>(group.tab)->StableId());
        const auto notify = wil::scope_exit([&]() noexcept {
            group.lease.Retire();
            _NotifyKeptSessionsChanged();
        });
        group.tab.Shutdown();
    }

    void ContentManager::DiscardAllKeptGroups()
    {
        // Closing a tab can synchronously change other groups. Snapshot the IDs
        // and recheck ownership so restored or claimed tabs are never closed.
        for (const auto& group : KeptGroups())
        {
            try
            {
                const auto id = group.Key();
                const auto it = _keptGroups.find(id);
                if (it != _keptGroups.end() && !it->second.restoring)
                {
                    DiscardKeptGroup(id);
                }
            }
            CATCH_LOG()
        }
    }

    void ContentManager::_NotifyKeptSessionsChanged() noexcept
    {
        try
        {
            KeptSessionsChanged.raise(*this, nullptr);
        }
        CATCH_LOG()
        try
        {
            KeepRunningTabsChanged.raise(*this, nullptr);
        }
        CATCH_LOG()
    }
}
