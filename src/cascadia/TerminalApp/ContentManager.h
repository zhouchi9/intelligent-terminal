/*++
Copyright (c) Microsoft Corporation
Licensed under the MIT license.

Class Name:
- ContentManager.h

Abstract:
- This is a helper class for tracking all of the terminal "content" instances of
  the Terminal. These are all the ControlInteractivity & ControlCore's of each
  of our TermControls. These are each assigned a GUID on creation, and stored in
  a map for later lookup.
- This is used to enable moving panes between windows. TermControl's are not
  thread-agile, so they cannot be reused on other threads. However, the content
  is. This helper, which exists as a singleton across all the threads in the
  Terminal app, allows each thread to create content, assign it to a
  TermControl, detach it from that control, and reattach to new controls on
  other threads.
- When you want to create a new TermControl, call CreateCore to instantiate a
  new content with a GUID for later reparenting.
- Detach can be used to temporarily remove a content from its hosted
  TermControl. After detaching, you can still use LookupCore &
  TermControl::AttachContent to re-attach to the content.
--*/
#pragma once

#include <mutex>
#include <string_view>
#include <json/json.h>
#include "ContentManager.g.h"
#include "SharedWta.h"
#include "../inc/CopilotResumeReport.h"

#include <inc/cppwinrt_utils.h>
namespace winrt::TerminalApp::implementation
{
    struct KeptWindowGeometry
    {
        winrt::Windows::Foundation::Rect bounds{};
        winrt::Windows::Foundation::IReference<winrt::Microsoft::Terminal::Settings::Model::LaunchPosition> position{ nullptr };
        uint64_t captureOrdinal{};
    };

    struct ContentManager : ContentManagerT<ContentManager>
    {
    public:
        ContentManager() = default;
        Microsoft::Terminal::Control::ControlInteractivity CreateCore(const Microsoft::Terminal::Control::IControlSettings& settings,
                                                                      const Microsoft::Terminal::Control::IControlAppearance& unfocusedAppearance,
                                                                      const Microsoft::Terminal::TerminalConnection::ITerminalConnection& connection);
        Microsoft::Terminal::Control::ControlInteractivity TryLookupCore(uint64_t id);
        bool TrackResumeDisposal(uint64_t contentId);
        void RegisterCopilotResumeReports(const Microsoft::Terminal::TerminalConnection::ITerminalConnection& connection, const winrt::hstring& providerId, std::string token);
        void ReceiveCopilotResumeReport(uint64_t contentId, const Microsoft::Terminal::TerminalConnection::ITerminalConnection& connection, std::string_view report);
        void Detach(const Microsoft::Terminal::Control::TermControl& control);

        void UpdateKeepRunningTab(const winrt::TerminalApp::Tab& tab);
        bool IsPaneKeepRunning(const winrt::guid& paneId) const;
        KeptWindowGeometry CaptureKeptWindowGeometry(const winrt::TerminalApp::TerminalPage& owner);
        void KeepTab(const winrt::TerminalApp::TerminalPage& owner, const winrt::TerminalApp::Tab& tab, const KeptWindowGeometry* geometry = nullptr);
        bool HasKeptSessions();
        bool IsKeptContent(uint64_t contentId);
        winrt::guid KeptGroupForPane(const winrt::guid& sessionId);
        winrt::Windows::Foundation::Collections::IMapView<winrt::guid, winrt::hstring> KeptGroups();
        winrt::Windows::Foundation::Collections::IVectorView<winrt::TerminalApp::TerminalPage> KeptPages();
        winrt::Windows::Foundation::Collections::IVectorView<winrt::TerminalApp::Tab> KeptTabs(const winrt::TerminalApp::TerminalPage& owner);
        winrt::TerminalApp::TerminalPage KeptGroupOwner(const winrt::guid& groupId);
        void MarkKeptGroupSelectedOnWindowClose(const winrt::TerminalApp::TerminalPage& owner, const winrt::guid& groupId);
        bool WasKeptGroupSelectedOnWindowClose(const winrt::guid& groupId);
        winrt::Windows::Foundation::Rect KeptGroupBounds(const winrt::guid& groupId);
        winrt::TerminalApp::WindowRequestedArgs KeptWindowRequest(const winrt::Windows::Foundation::Collections::IVectorView<winrt::guid>& groups);
        winrt::TerminalApp::Tab BeginReattachKeptGroup(const winrt::guid& groupId);
        void CompleteKeptGroupReattach(const winrt::guid& groupId, bool committed);
        void NotifyPaneWindowChanged(const winrt::guid& paneId, uint64_t windowId);
        void DiscardKeptGroup(const winrt::guid& groupId);
        void DiscardAllKeptGroups();
        winrt::Windows::Foundation::Collections::IVectorView<winrt::TerminalApp::IPaneContent> KeptPanes();

        til::typed_event<winrt::TerminalApp::ContentManager, winrt::Windows::Foundation::IInspectable> KeptSessionsChanged;
        til::typed_event<winrt::TerminalApp::ContentManager, winrt::Windows::Foundation::IInspectable> KeepRunningTabsChanged;
        til::typed_event<winrt::TerminalApp::ContentManager, winrt::hstring> DetachedSessionEvent;
        til::event<winrt::delegate<winrt::guid, uint64_t>> PaneWindowChanged;

    private:
        mutable std::mutex _mutex;
        struct CopilotResumeRegistration
        {
            winrt::weak_ref<Microsoft::Terminal::TerminalConnection::ITerminalConnection> connection;
            ::Microsoft::Terminal::CopilotResume::Receiver receiver;
            winrt::hstring providerId;
        };
        // Launch initialization precedes content creation. These pending entries
        // contain validators only and are consumed by the matching connection.
        std::unordered_map<winrt::guid, CopilotResumeRegistration> _pendingCopilotResumeReceivers;
        struct TerminalContent
        {
            Microsoft::Terminal::Control::ControlInteractivity core;
            bool trackResumeDisposal{ false };
            std::optional<CopilotResumeRegistration> copilotResumeReceiver;
            winrt::weak_ref<Microsoft::Terminal::TerminalConnection::ITerminalConnection> restoreConnection;
        };
        std::unordered_map<uint64_t, TerminalContent> _content;
        struct KeptGroup
        {
            winrt::TerminalApp::TerminalPage owner{ nullptr };
            winrt::TerminalApp::Tab tab{ nullptr };
            KeptWindowGeometry geometry;
            bool restoring{ false };
            SharedWtaLease lease;
            bool selectedOnWindowClose{ false };
        };
        // All windows share this dispatcher. Retaining the tab and its event owner
        // preserves the live pane tree, helper lifetime and background protocol routing.
        winrt::Windows::System::DispatcherQueue _dispatcher{ winrt::Windows::System::DispatcherQueue::GetForCurrentThread() };
        std::unordered_map<winrt::guid, KeptGroup> _keptGroups;
        uint64_t _keptGeometryCaptureOrdinal{};
        // Only kept groups own retention; the sidebar index must not keep tabs alive.
        std::unordered_map<winrt::hstring, winrt::weak_ref<winrt::TerminalApp::Tab>> _keepRunningTabs;
        void _CheckThread() const;
        void _NotifyKeptSessionsChanged() noexcept;

        void _closedHandler(const winrt::Windows::Foundation::IInspectable& sender,
                            const winrt::Windows::Foundation::IInspectable& e);
    };
}
