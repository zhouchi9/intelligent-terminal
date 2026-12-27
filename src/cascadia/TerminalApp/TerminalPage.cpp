
// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.

#include "pch.h"
#include "TerminalPage.h"
#include "ProgramStatusPresentation.h"
#include "ProgressPresentation.h"
#include "TabStrip.h"
#include "TabHeaderControl.h"
#include "CommandPalette.h"

#include <filesystem>
#include <iomanip>
#include <icu.h>
#include <Shlwapi.h>
#include <winrt/Windows.Globalization.NumberFormatting.h>

#include <json/json.h>
#include <TerminalCore/ControlKeyStates.hpp>
#include <TerminalThemeHelpers.h>
#include <ScopedResourceLoader.h>
#include <til/hash.h>
#include <til/io.h>
#include <til/unicode.h>
#include <Utils.h>

#include "../../types/inc/ColorFix.hpp"
#include "../../types/inc/utils.hpp"
#include "../WinRTUtils/inc/WtExeUtils.h"
#include "../inc/NewTabMenuUtils.h"
#include "../inc/RtlHelper.h"
#include "../inc/WtaProcess.h"
#include "../TerminalSettingsAppAdapterLib/TerminalSettings.h"
#include "ContentTransfer.h"
#include "ContentManager.h"
#include "App.h"
#include "AppLogic.h"
#include "DebugTapConnection.h"
#include "../inc/WindowPersistence.h"
#include "MarkdownPaneContent.h"
#include "Remoting.h"
#include "ScratchpadContent.h"
#include "SettingsPaneContent.h"
#include "SharedWta.h"
#include "SnippetsPaneContent.h"
#include "TabRowControl.h"
#include <fstream>
#include "TerminalSettingsCache.h"
using namespace winrt::Microsoft::Management::Deployment;
using namespace winrt::Microsoft::Terminal::Control;
using namespace winrt::Microsoft::Terminal::Settings::Model;
using namespace winrt::Microsoft::Terminal::TerminalConnection;
using namespace winrt::Microsoft::Terminal;
using namespace winrt::Windows::ApplicationModel::DataTransfer;
using namespace winrt::Windows::Foundation::Collections;
using namespace winrt::Windows::System;
using namespace winrt::Windows::UI;
using namespace winrt::Windows::UI::Core;
using namespace winrt::Windows::UI::Text;
using namespace winrt::Windows::UI::Xaml::Controls;
using namespace winrt::Windows::UI::Xaml;
using namespace winrt::Windows::UI::Xaml::Media;
// Keep direct pane dismissal disabled until split-pane chrome exposes the same affordance.
static constexpr bool PaneDismissActionsEnabled = false;
using namespace ::TerminalApp;
using namespace ::Microsoft::Console;
using namespace ::Microsoft::Terminal::Core;
using namespace std::chrono_literals;

static constexpr double railMin = 180.0;
static constexpr double railMax = 480.0;
static constexpr double railCollapsedWidth = 46.0;
static constexpr auto sidebarHistoryMasterRecoveryTimeout = std::chrono::seconds{ 15 };
static constexpr auto sidebarHistoryFastRefreshInterval = std::chrono::seconds{ 5 };
static constexpr auto sidebarHistoryRefreshInterval = std::chrono::seconds{ 60 };

#define HOOKUP_ACTION(action) _actionDispatch->action({ this, &TerminalPage::_Handle##action });

namespace winrt
{
    namespace MUX = Microsoft::UI::Xaml;
    namespace WUX = Windows::UI::Xaml;
    using IInspectable = Windows::Foundation::IInspectable;
    using VirtualKeyModifiers = Windows::System::VirtualKeyModifiers;
}

namespace clipboard
{
    static SRWLOCK lock = SRWLOCK_INIT;

    struct ClipboardHandle
    {
        explicit ClipboardHandle(bool open) :
            _open{ open }
        {
        }

        ~ClipboardHandle()
        {
            if (_open)
            {
                ReleaseSRWLockExclusive(&lock);
                CloseClipboard();
            }
        }

        explicit operator bool() const noexcept
        {
            return _open;
        }

    private:
        bool _open = false;
    };

    ClipboardHandle open(HWND hwnd)
    {
        // Turns out, OpenClipboard/CloseClipboard are not thread-safe whatsoever,
        // and on CloseClipboard, the GetClipboardData handle may get freed.
        // The problem is that WinUI also uses OpenClipboard (through WinRT which uses OLE),
        // and so even with this mutex we can still crash randomly if you copy something via WinUI.
        // Makes you wonder how many Windows apps are subtly broken, huh.
        AcquireSRWLockExclusive(&lock);

        bool success = false;

        // OpenClipboard may fail to acquire the internal lock --> retry.
        for (DWORD sleep = 10;; sleep *= 2)
        {
            if (OpenClipboard(hwnd))
            {
                success = true;
                break;
            }
            // 10 iterations
            if (sleep > 10000)
            {
                break;
            }
            Sleep(sleep);
        }

        if (!success)
        {
            ReleaseSRWLockExclusive(&lock);
        }

        return ClipboardHandle{ success };
    }

    void write(wil::zwstring_view text, std::string_view html, std::string_view rtf)
    {
        static const auto regular = [](const UINT format, const void* src, const size_t bytes) {
            wil::unique_hglobal handle{ THROW_LAST_ERROR_IF_NULL(GlobalAlloc(GMEM_MOVEABLE, bytes)) };

            const auto locked = GlobalLock(handle.get());
            memcpy(locked, src, bytes);
            GlobalUnlock(handle.get());

            THROW_LAST_ERROR_IF_NULL(SetClipboardData(format, handle.get()));
            handle.release();
        };
        static const auto registered = [](const wchar_t* format, const void* src, size_t bytes) {
            const auto id = RegisterClipboardFormatW(format);
            if (!id)
            {
                LOG_LAST_ERROR();
                return;
            }
            regular(id, src, bytes);
        };

        EmptyClipboard();

        if (!text.empty())
        {
            // As per: https://learn.microsoft.com/en-us/windows/win32/dataxchg/standard-clipboard-formats
            //   CF_UNICODETEXT: [...] A null character signals the end of the data.
            // --> We add +1 to the length. This works because .c_str() is null-terminated.
            regular(CF_UNICODETEXT, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
        }

        if (!html.empty())
        {
            registered(L"HTML Format", html.data(), html.size());
        }

        if (!rtf.empty())
        {
            registered(L"Rich Text Format", rtf.data(), rtf.size());
        }
    }

    winrt::hstring read()
    {
        // This handles most cases of pasting text as the OS converts most formats to CF_UNICODETEXT automatically.
        if (const auto handle = GetClipboardData(CF_UNICODETEXT))
        {
            const wil::unique_hglobal_locked lock{ handle };
            const auto str = static_cast<const wchar_t*>(lock.get());
            if (!str)
            {
                return {};
            }

            const auto maxLen = GlobalSize(handle) / sizeof(wchar_t);
            const auto len = wcsnlen(str, maxLen);
            return winrt::hstring{ str, gsl::narrow_cast<uint32_t>(len) };
        }

        // We get CF_HDROP when a user copied a file with Ctrl+C in Explorer and pastes that into the terminal (among others).
        if (const auto handle = GetClipboardData(CF_HDROP))
        {
            const wil::unique_hglobal_locked lock{ handle };
            const auto drop = static_cast<HDROP>(lock.get());
            if (!drop)
            {
                return {};
            }

            const auto cap = DragQueryFileW(drop, 0, nullptr, 0);
            if (cap == 0)
            {
                return {};
            }

            auto buffer = winrt::impl::hstring_builder{ cap };
            const auto len = DragQueryFileW(drop, 0, buffer.data(), cap + 1);
            if (len == 0)
            {
                return {};
            }

            return buffer.to_hstring();
        }

        return {};
    }
} // namespace clipboard

namespace winrt::TerminalApp::implementation
{
    static std::optional<winrt::guid> _TryParsePaneSessionId(std::string_view value) noexcept;
    static winrt::hstring _ResolveEffectiveLanguage(const winrt::Microsoft::Terminal::Settings::Model::GlobalAppSettings& globals);
    TerminalPage::TerminalPage(TerminalApp::WindowProperties properties, const TerminalApp::ContentManager& manager) :
        _tabs{ winrt::single_threaded_observable_vector<TerminalApp::Tab>() },
        _mruTabs{ winrt::single_threaded_observable_vector<TerminalApp::Tab>() },
        _manager{ manager },
        _hostingHwnd{},
        _WindowProperties{ std::move(properties) }
    {
        InitializeComponent();
        _WindowProperties.PropertyChanged({ get_weak(), &TerminalPage::_windowPropertyChanged });
        _keepRunningTabsChangedToken = winrt::get_self<implementation::ContentManager>(_manager)->KeepRunningTabsChanged(
            [weakThis{ get_weak() }](auto&&, auto&&) {
                if (const auto page = weakThis.get())
                {
                    page->_UpdateSidebarHistoryCurrentSession();
                }
            });
        _paneWindowChangedToken = winrt::get_self<implementation::ContentManager>(_manager)->PaneWindowChanged(
            [weakThis{ get_weak() }](const winrt::guid& paneId, const uint64_t ownerWindowId) {
                if (const auto page = weakThis.get(); page && page->_tabStrip)
                {
                    const auto currentWindowId = page->_WindowProperties.WindowId();
                    const auto strip = winrt::get_self<implementation::TabStrip>(page->_tabStrip);
                    strip->UpdateHistoryPaneOwnership([&](const winrt::hstring& rowPaneId) -> std::optional<bool> {
                        if (_TryParsePaneSessionId(winrt::to_string(rowPaneId)) == paneId)
                        {
                            return currentWindowId != 0 && ownerWindowId != 0 && currentWindowId != ownerWindowId;
                        }
                        return std::nullopt;
                    });
                    page->_ApplyTabListProjection();
                }
            });
    }

    TerminalPage::~TerminalPage()
    {
        winrt::get_self<implementation::ContentManager>(_manager)->KeepRunningTabsChanged(_keepRunningTabsChangedToken);
        winrt::get_self<implementation::ContentManager>(_manager)->PaneWindowChanged(_paneWindowChangedToken);
        _sidebarIntroductionShuttingDown = true;
        _ReleaseSidebarIntroduction(false);
        if (_sidebarIntroductionTimer)
        {
            _sidebarIntroductionTimer.Stop();
        }
        _StopSidebarHistoryRefreshTimer();
        if constexpr (Feature_RichTabProviders::IsEnabled())
        {
            std::vector<::Microsoft::Terminal::RichTab::Provider::ProviderBroker::AttachmentId> attachments;
            {
                std::lock_guard lock{ _richTabAttachmentsMutex };
                attachments.reserve(_richTabAttachments.size());
                for (const auto& [_, attachment] : _richTabAttachments)
                {
                    attachments.emplace_back(attachment.id);
                }
                _richTabAttachments.clear();
            }
            auto& broker = ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::Instance();
            for (const auto attachment : attachments)
            {
                broker.Detach(attachment);
            }
        }

        // wta-helper processes are conpty children of TermControl and so
        // are torn down by the standard pane teardown path. No per-page
        // wta-process watch state to disarm here (removed in Phase 5).
    }

    // Method Description:
    // - implements the IInitializeWithWindow interface from shobjidl_core.
    // - We're going to use this HWND as the owner for the ConPTY windows, via
    //   ConptyConnection::ReparentWindow. We need this for applications that
    //   call GetConsoleWindow, and attempt to open a MessageBox for the
    //   console. By marking the conpty windows as owned by the Terminal HWND,
    //   the message box will be owned by the Terminal window as well.
    //   - see GH#2988
    HRESULT TerminalPage::Initialize(HWND hwnd)
    {
        if (!_hostingHwnd.has_value())
        {
            // GH#13211 - if we haven't yet set the owning hwnd, reparent all the controls now.
            for (const auto& tab : _tabs)
            {
                if (auto tabImpl{ _GetTabImpl(tab) })
                {
                    tabImpl->GetRootPane()->WalkTree([&](auto&& pane) {
                        if (const auto& term{ pane->GetTerminalControl() })
                        {
                            term.OwningHwnd(reinterpret_cast<uint64_t>(hwnd));
                        }
                    });
                }
                // We don't need to worry about resetting the owning hwnd for the
                // SUI here. GH#13211 only repros for a defterm connection, where
                // the tab is spawned before the window is created. It's not
                // possible to make a SUI tab like that, before the window is
                // created. The SUI could be spawned as a part of a window restore,
                // but that would still work fine. The window would be created
                // before restoring previous tabs in that scenario.
            }
        }

        _hostingHwnd = hwnd;
        return S_OK;
    }

    // INVARIANT: This needs to be called on OUR UI thread!
    void TerminalPage::SetSettings(CascadiaSettings settings, bool needRefreshUI)
    {
        assert(Dispatcher().HasThreadAccess());
        const bool firstLoad = (_settings == nullptr);
        if (firstLoad)
        {
            // Create this only on the first time we load the settings.
            _terminalSettingsCache = std::make_shared<TerminalSettingsCache>(settings);
        }
        const auto requestedTabLayout = settings.GlobalSettings().TabLayout();
        _settings = settings;
        if (!firstLoad && needRefreshUI)
        {
            const auto generation =
                winrt::TerminalApp::implementation::SharedWta::Instance().GetSettingsGeneration(settings);
            _settingsReloadRequestId =
                "settings-" +
                std::to_string(generation) +
                "-";
        }
        if (needRefreshUI)
        {
            _RefreshUIForSettingsReload();
        }

        if (!firstLoad && _tabRow)
        {
            const bool applied = _ApplyTabLayout(requestedTabLayout);
            if (const auto infoBar = FindName(L"TabLayoutRestartInfoBar").try_as<MUX::Controls::InfoBar>())
            {
                infoBar.IsOpen(!applied);
            }
        }

        _ApplySidebarFilterSettings();

        // Re-evaluate which edge the rail docks to after a settings reload;
        // a sidebarSide change takes full effect on the next layout reshape
        // (or immediately via the titlebar flip button).
        _UpdateRailOnRightFlag();

        // Upon settings update we reload the system settings for scrolling as well.
        // TODO: consider reloading this value periodically.
        _systemRowsToScroll = _ReadSystemRowsToScroll();
    }

    bool TerminalPage::IsRunningElevated() const noexcept
    {
        // GH#2455 - Make sure to try/catch calls to Application::Current,
        // because that _won't_ be an instance of TerminalApp::App in the
        // LocalTests
        try
        {
            return Application::Current().as<TerminalApp::App>().Logic().IsRunningElevated();
        }
        CATCH_LOG();
        return false;
    }
    bool TerminalPage::CanDragDrop() const noexcept
    {
        try
        {
            return Application::Current().as<TerminalApp::App>().Logic().CanDragDrop();
        }
        CATCH_LOG();
        return true;
    }

    void TerminalPage::Create()
    {
        // Hookup the key bindings
        _HookupKeyBindings(_settings.ActionMap());

        _tabContent = this->TabContent();
        _tabRow = this->TabRow();
        _tabView = _tabRow.TabView();
        _tabStrip = this->VerticalTabStrip();
        GettingFocus([weakThis{ get_weak() }](auto&&, const WUX::Input::GettingFocusEventArgs& args) {
            if (const auto page = weakThis.get())
            {
                page->_sidebarKeyboardEntry.Preparing(
                    page->_IsSidebarElement(args.OldFocusedElement()),
                    page->_IsSidebarElement(args.NewFocusedElement()),
                    args.InputDevice() == WUX::Input::FocusInputDeviceKind::Keyboard || page->_sidebarKeyboardAction);
            }
        });
        GotFocus([weakThis{ get_weak() }](auto&&, const WUX::RoutedEventArgs& args) {
            if (const auto page = weakThis.get(); page && page->_sidebarKeyboardEntry.Focused(page->_IsSidebarElement(args.OriginalSource())))
            {
                TraceLoggingWrite(
                    g_hTerminalAppProvider,
                    "SidebarKeyboardEntered",
                    TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                    TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
            }
        });
        _sidebarPaneFocusStop = WUX::Controls::Button{};
        _sidebarPaneFocusStop.IsTabStop(false);
        _sidebarPaneFocusStop.IsHitTestVisible(false);
        _sidebarPaneFocusStop.HorizontalAlignment(WUX::HorizontalAlignment::Stretch);
        _sidebarPaneFocusStop.VerticalAlignment(WUX::VerticalAlignment::Stretch);
        _sidebarPaneFocusStop.Background(WUX::Media::SolidColorBrush{ Windows::UI::Colors::Transparent() });
        _sidebarPaneFocusStop.BorderThickness(WUX::Thickness{});
        _sidebarPaneFocusStop.FocusVisualMargin(WUX::Thickness{});
        Automation::AutomationProperties::SetAutomationId(_sidebarPaneFocusStop, L"SidebarShellPaneFocusStop");
        Automation::AutomationProperties::SetName(_sidebarPaneFocusStop, RS_(L"ShellPaneFocusStopName"));
        Automation::AutomationProperties::SetHelpText(_sidebarPaneFocusStop, RS_(L"ShellPaneFocusStopHelpText"));
        _sidebarPaneFocusStop.LostFocus([weakThis{ get_weak() }](const auto&, const auto&) {
            if (const auto page = weakThis.get())
            {
                page->_sidebarPaneFocusStop.IsTabStop(false);
            }
        });
        _sidebarPaneFocusStop.Click([weakThis{ get_weak() }](const auto&, const auto&) {
            if (const auto page = weakThis.get())
            {
                if (const auto shell = page->_sidebarPaneFocusShell.get())
                {
                    page->_TryFocusSidebarInput(shell);
                }
            }
        });
        _sidebarPaneFocusStop.KeyDown({ get_weak(), &TerminalPage::_KeyDownHandler });
        _tabStrip.PreviewKeyDown({ get_weak(), &TerminalPage::_SidebarTabFocusKeyDown });
        _tabStrip.PreviewKeyDown({ get_weak(), &TerminalPage::_SidebarF6FocusKeyDown });
        _tabRow.PreviewKeyDown({ get_weak(), &TerminalPage::_SidebarF6FocusKeyDown });
        winrt::get_self<implementation::TabRowControl>(_tabRow)->VerticalTitleBarContent().PreviewKeyDown(
            { get_weak(), &TerminalPage::_SidebarF6FocusKeyDown });
        winrt::get_self<implementation::TabRowControl>(_tabRow)->VerticalRailToggleButton().PreviewKeyDown(
            { get_weak(), &TerminalPage::_SidebarTabFocusKeyDown });
        winrt::get_self<implementation::TabRowControl>(_tabRow)->VerticalRailToggleButton().PreviewKeyDown(
            { get_weak(), &TerminalPage::_SidebarF6FocusKeyDown });
        _tabContent.PreviewKeyDown({ get_weak(), &TerminalPage::_SidebarTabFocusKeyDown });
        _tabContent.PreviewKeyDown({ get_weak(), &TerminalPage::_SidebarF6FocusKeyDown });
        _ApplySidebarFilterSettings();
        auto tabRowImpl = winrt::get_self<implementation::TabRowControl>(_tabRow);
        _rearranging = false;
        _hasTitlebarHost = _settings.GlobalSettings().ShowTabsInTitlebar();

        const auto language = _ResolveEffectiveLanguage(_settings.GlobalSettings());
        _isRightToLeft = ::Microsoft::Terminal::RtlHelper::IsRtlLocale(language);
        _UpdateRailOnRightFlag();
        const auto flowDirection = _isRightToLeft ? FlowDirection::RightToLeft : FlowDirection::LeftToRight;
        _tabRow.FlowDirection(flowDirection);
        _tabStrip.FlowDirection(flowDirection);
        if (const auto titlebar = tabRowImpl->VerticalTitleBarContent().try_as<FrameworkElement>())
        {
            titlebar.FlowDirection(flowDirection);
        }

        // Spec A §1: layout is driven by the tabLayout global setting.
        if (_settings.GlobalSettings().TabLayout() == TabLayout::Vertical)
        {
            _tabRow.IsVerticalLayout(true);
        }
        // Cache the layout mode so the routing helpers (_tabItems /
        // _selectedTabItem) don't have to reach into _tabRow on every call.
        _isVerticalLayout = _tabRow.IsVerticalLayout();
        _isVerticalRailCollapsed = _startupSidebarCollapsed.value_or(_settings.GlobalSettings().SidebarCollapsed());
        _ApplyVerticalLayoutReshape(true);
        if (_isVerticalLayout)
        {
            _tabStrip.IsRailCollapsed(_isVerticalRailCollapsed);
            _SetVerticalRailColumnWidth(_isVerticalRailCollapsed ? railCollapsedWidth : _verticalRailWidth);
        }

        const auto canDragDrop = CanDragDrop();

        _tabView.CanReorderTabs(canDragDrop);
        _tabView.CanDragTabs(canDragDrop);
        _tabView.TabDragStarting({ get_weak(), &TerminalPage::_TabDragStarted });
        _tabView.TabDragCompleted({ get_weak(), &TerminalPage::_TabDragCompleted });

        _horizontalNewTabButton = tabRowImpl->NewTabButton();
        _verticalNewTabButton = tabRowImpl->VerticalNewTabButton();
        _newTabButton = _isVerticalLayout ? _verticalNewTabButton : _horizontalNewTabButton;
        _workspaceFlyout = tabRowImpl->WorkspaceFlyout();
        _workspaceDropdown = tabRowImpl->WorkspaceDropdown();

        // Set the initial workspace name from the window name.
        // Use raw WindowName() so unnamed windows show no text.
        _tabRow.WorkspaceName(_WindowProperties.WindowName());

        // Rebuild the workspace flyout each time it opens so it always
        // reflects the latest set of persisted workspaces.
        _workspaceFlyout.Opening([weakThis{ get_weak() }](auto&&, auto&&) {
            if (auto page{ weakThis.get() })
            {
                page->_PopulateWorkspaceFlyout();
            }
        });

        _UpdateTabLayoutHost();
        _highContrastChangedRevoker = Windows::UI::ViewManagement::AccessibilitySettings{}.HighContrastChanged(auto_revoke, [weakThis{ get_weak() }, dispatcher{ Dispatcher() }](auto&&, auto&&) {
            try
            {
                dispatcher.RunAsync(Windows::UI::Core::CoreDispatcherPriority::Normal, [weakThis]() {
                    if (const auto self = weakThis.get())
                    {
                        self->_updateThemeColors();
                    }
                });
            }
            CATCH_LOG();
        });
        _updateThemeColors();

        // Initialize the state of the CloseButtonOverlayMode property of
        // our TabView, to match the tab.showCloseButton property in the theme.
        if (const auto theme = _settings.GlobalSettings().CurrentTheme())
        {
            const auto visibility = theme.Tab() ? theme.Tab().ShowCloseButton() : Settings::Model::TabCloseButtonVisibility::Always;

            _tabItemMiddleClickHookEnabled = visibility == Settings::Model::TabCloseButtonVisibility::Never;

            switch (visibility)
            {
            case Settings::Model::TabCloseButtonVisibility::Never:
                _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::Auto);
                break;
            case Settings::Model::TabCloseButtonVisibility::Hover:
                _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::OnPointerOver);
                break;
            default:
                _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::Always);
                break;
            }
        }

        // Hookup our event handlers to the ShortcutActionDispatch
        _RegisterActionCallbacks();

        //Event Bindings (Early)
        const auto registerNewTabButton = [weakThis{ get_weak() }](const MUX::Controls::SplitButton& button) {
            button.Click([weakThis](auto&&, auto&&) {
                if (auto page{ weakThis.get() })
                {
                    TraceLoggingWrite(
                        g_hTerminalAppProvider,
                        "NewTabMenuDefaultButtonClicked",
                        TraceLoggingDescription("Event emitted when the default button from the new tab split button is invoked"),
                        TraceLoggingValue(page->NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
                        TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                        TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

                    page->_OpenNewTerminalViaDropdown(NewTerminalArgs());
                }
            });
            button.Drop([weakThis](const auto& sender, const auto& args) {
                if (const auto page{ weakThis.get() })
                {
                    page->_NewTerminalByDrop(sender, args);
                }
            });
        };
        registerNewTabButton(_horizontalNewTabButton);
        registerNewTabButton(_verticalNewTabButton);
        _tabView.SelectionChanged({ this, &TerminalPage::_OnTabSelectionChanged });
        _tabView.TabCloseRequested({ this, &TerminalPage::_OnTabCloseRequested });
        _tabView.TabItemsChanged({ this, &TerminalPage::_OnTabItemsChanged });

        _tabView.TabDragStarting({ this, &TerminalPage::_onTabDragStarting });
        _tabView.TabStripDragOver({ this, &TerminalPage::_onTabStripDragOver });
        _tabView.TabStripDrop({ this, &TerminalPage::_onTabStripDrop });
        _tabView.TabDroppedOutside({ this, &TerminalPage::_onTabDroppedOutside });

        // Both controls remain alive for the lifetime of the page. Register
        // both event surfaces once so a settings reload can switch layouts
        // without accumulating duplicate handlers.
        _tabStrip.CanReorderTabs(canDragDrop);
        _tabStrip.CanDragTabs(canDragDrop);
        _tabStrip.TabDragCompleted({ get_weak(), &TerminalPage::_TabDragCompleted });
        _tabStrip.SelectionChanged({ this, &TerminalPage::_OnTabStripSelectionChanged });
        _tabStrip.TabCloseRequested({ this, &TerminalPage::_OnTabStripCloseRequested });
        _tabStrip.TabItemsChanged({ this, &TerminalPage::_OnTabItemsChanged });
        _tabStrip.TabDragStarting({ this, &TerminalPage::_OnTabStripDragStarting });
        _tabStrip.TabStripDragOver({ this, &TerminalPage::_onTabStripDragOver });
        _tabStrip.TabStripDrop({ this, &TerminalPage::_onTabStripDrop });
        _tabStrip.TabDroppedOutside({ this, &TerminalPage::_OnTabStripDroppedOutside });
        _tabStrip.TabRenameRequested([weakThis{ get_weak() }](auto&&, const auto& args) {
            if (const auto page = weakThis.get())
            {
                if (const auto tab = page->_GetTabByTabViewItem(args.Tab()))
                {
                    if (const auto tabImpl = page->_GetTabImpl(tab))
                    {
                        tabImpl->ActivateTabRenamer();
                    }
                }
            }
        });
        winrt::get_self<implementation::TabStrip>(_tabStrip)->HeaderTitleChangeRequested([weakThis = get_weak()](const auto& item, const auto& title) {
            if (const auto page = weakThis.get())
            {
                if (const auto tab = page->_GetTabByTabViewItem(item))
                {
                    page->_GetTabImpl(tab)->SetTabText(title);
                }
            }
        });
        _tabStrip.TabFocusRequested([weakThis{ get_weak() }](auto&&, const auto& args) {
            if (const auto page = weakThis.get())
            {
                if (const auto tab = page->_GetTabByTabViewItem(args.Tab()))
                {
                    const auto tabImpl = page->_GetTabImpl(tab);
                    const auto content = tab.Content();
                    uint32_t contentIndex{};
                    const auto isDisplayed = content &&
                                             page->_tabContent.Children().IndexOf(content, contentIndex) &&
                                             content.Opacity() == 1.0 &&
                                             content.IsHitTestVisible();
                    if (!isDisplayed)
                    {
                        if (page->_selectedTabItem() == tab.TabViewItem())
                        {
                            page->_UpdatedSelectedTab(tab);
                        }
                        else if (const auto index = page->_GetTabIndex(tab))
                        {
                            page->_SelectTab(*index);
                        }
                    }
                    tabImpl->RequestFocusActiveControl.raise();
                }
            }
        });
        _tabStrip.PaneActivationRequested([weakThis{ get_weak() }](auto&&, const auto& args) {
            if (const auto page = weakThis.get())
            {
                page->_ActivatePaneFromTabStrip(args);
            }
        });
        _tabStrip.PaneCloseRequested([weakThis{ get_weak() }](auto&&, const auto& args) {
            if (const auto page = weakThis.get())
            {
                page->_ClosePaneFromTabStrip(args);
            }
        });
        _tabStrip.FilterChanged([weakThis{ get_weak() }](const auto& sender, auto&&) {
            if (const auto page = weakThis.get())
            {
                page->_tabFilterMode = sender.FilterMode();
                page->_ApplyTabListProjection();
            }
        });
        _tabStrip.SearchActivationRequested([weakThis{ get_weak() }](auto&&, auto&&) {
            if (const auto page = weakThis.get())
            {
                page->_suppressTabFocusRequests = true;
                for (const auto& tab : page->_tabs)
                {
                    if (const auto tabImpl = page->_GetTabImpl(tab))
                    {
                        tabImpl->CancelTabRename();
                    }
                }
                page->_DismissTabContextMenus();
                if (page->_tabColorPicker)
                {
                    page->_tabColorPicker.Hide();
                }
                page->Dispatcher().RunAsync(CoreDispatcherPriority::Low, [weakPage = page->get_weak()]() {
                    if (const auto currentPage = weakPage.get())
                    {
                        currentPage->_suppressTabFocusRequests = false;
                    }
                });
            }
        });
        _tabStrip.SearchChanged([weakThis{ get_weak() }](const auto& sender, auto&&) {
            if (const auto page = weakThis.get())
            {
                const auto wasSearchActive = page->_tabSearchActive;
                page->_tabSearchActive = sender.SearchActive();
                page->_tabSearchQuery = sender.SearchQuery();
                page->_ApplyTabListProjection(nullptr, false);
                page->_suppressTabFocusRequests = false;
                if (!wasSearchActive && page->_IsTabSearchEffective())
                {
                    TraceLoggingWrite(
                        g_hTerminalAppProvider,
                        "SidebarSearchOpened",
                        TraceLoggingDescription("User opened sidebar tab search"),
                        TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                        TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
                }
            }
        });
        winrt::get_self<implementation::TabStrip>(_tabStrip)->GroupExpansionChanged([weakThis{ get_weak() }](auto&&, const auto& item) {
            if (const auto page = weakThis.get(); page && page->_IsTabSearchEffective())
            {
                if (const auto tab = page->_GetTabByTabViewItem(item))
                {
                    page->_ApplyTabListProjection(tab, false);
                }
            }
        });
        _tabStrip.KeyDown({ get_weak(), &TerminalPage::_KeyDownHandler });
        _tabStrip.PreviewKeyDown({ get_weak(), &TerminalPage::_SidebarNavigationKeyDown });
        _tabRow.PreviewKeyDown({ get_weak(), &TerminalPage::_SidebarNavigationKeyDown });
        winrt::get_self<implementation::TabStrip>(_tabStrip)->DisplayOptionsKeyDown([weakThis{ get_weak() }](auto&&, const auto& e) {
            if (const auto page = weakThis.get(); page && page->_isVerticalLayout && !e.Handled())
            {
                page->_DispatchKeyEvent(e, KeyDispatchScope::SidebarFilters);
            }
        });
        _tabStrip.HistoryActivationRequested([weakThis{ get_weak() }](auto&&, const auto& args) {
            if (const auto page = weakThis.get(); page && args)
            {
                page->_ActivateSidebarHistoryItem(args.Item());
            }
        });
        winrt::get_self<implementation::TabStrip>(_tabStrip)->HistoryProjectionChanged([weakThis{ get_weak() }]() {
            if (const auto page = weakThis.get())
            {
                page->_UpdateSidebarHistoryCurrentSession();
            }
        });
        if constexpr (Feature_RichTabProviders::IsEnabled())
        {
            constexpr std::string_view gitStatusProviderId{ "com.microsoft.intelligent-terminal.git-status" };
            auto& richTabBroker = ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::Instance();
            richTabBroker.SetFieldDisplayNames(
                gitStatusProviderId,
                {
                    { "workingDirectory", winrt::to_string(RS_(L"VerticalTabsMetadataWorkingDirectory/Text")) },
                    { "repository", winrt::to_string(RS_(L"VerticalTabsMetadataRepository/Text")) },
                    { "branch", winrt::to_string(RS_(L"VerticalTabsMetadataBranch/Text")) },
                    { "changes", winrt::to_string(RS_(L"VerticalTabsMetadataChanges/Text")) },
                });
            if (const auto fields = richTabBroker.VisibleFields(gitStatusProviderId))
            {
                const auto contains = [&](const std::string_view field) {
                    return std::find(fields->begin(), fields->end(), field) != fields->end();
                };
                _tabStrip.RichTabWorkingDirectoryVisible(contains("workingDirectory"));
                _tabStrip.RichTabRepositoryVisible(contains("repository"));
                _tabStrip.RichTabBranchVisible(contains("branch"));
                _tabStrip.RichTabChangesVisible(contains("changes"));
            }
            _richTabVisibleFields = _SelectedRichTabVisibleFields();
            _LogSidebarRowFieldsTelemetry("Launch");
            _tabStrip.VisibleFieldsChanged([weakThis{ get_weak() }](const auto&, auto&&) {
                if (const auto page = weakThis.get())
                {
                    const auto fields = page->_SelectedRichTabVisibleFields();
                    const auto changed = page->_richTabVisibleFields != fields;
                    page->_richTabVisibleFields = fields;
                    auto& broker = ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::Instance();
                    std::vector<::Microsoft::Terminal::RichTab::Provider::ProviderBroker::AttachmentId> attachments;
                    {
                        std::lock_guard lock{ page->_richTabAttachmentsMutex };
                        attachments.reserve(page->_richTabAttachments.size());
                        for (const auto& [_, attachment] : page->_richTabAttachments)
                        {
                            attachments.emplace_back(attachment.id);
                        }
                    }
                    for (const auto attachment : attachments)
                    {
                        broker.SetVisibleFields(attachment, "com.microsoft.intelligent-terminal.git-status", fields);
                    }
                    if (changed)
                    {
                        page->_LogSidebarRowFieldsTelemetry("UserChange");
                    }
                    for (const auto& runtime : page->_RuntimeTabs())
                    {
                        if (const auto tab = page->_GetTabImpl(runtime))
                        {
                            page->_UpdateProgramStatusForTab(*tab);
                            page->_RefreshTabStripPaneItems(tab);
                        }
                    }
                }
            });
        }
        else
        {
            winrt::get_self<implementation::TabStrip>(_tabStrip)->RichTabMetadataControlsVisible(false);
        }
        _tabRow.RailCollapseRequested({ this, &TerminalPage::_OnVerticalRailCollapseRequested });
        _tabStrip.RailCollapseRequested({ this, &TerminalPage::_OnVerticalRailCollapseRequested });
        _tabStrip.CompactNewTabRequested([weakThis{ get_weak() }](auto&&, auto&&) {
            if (const auto page = weakThis.get(); page && page->_isVerticalLayout && !page->_changingTabLayout)
            {
                page->_OpenNewTerminalViaDropdown(NewTerminalArgs());
            }
        });
        _tabStrip.CompactNewTabMenuRequested([weakThis{ get_weak() }](auto&&, const auto& anchor) {
            if (const auto page = weakThis.get(); page && page->_isVerticalLayout && !page->_changingTabLayout)
            {
                if (const auto target = anchor.try_as<WUX::FrameworkElement>())
                {
                    page->_newTabButton.Flyout().ShowAt(target);
                }
            }
        });
        _CreateNewTabFlyout();

        _UpdateTabWidthMode();

        // Settings AllowDependentAnimations will affect whether animations are
        // enabled application-wide, so we don't need to check it each time we
        // want to create an animation.
        WUX::Media::Animation::Timeline::AllowDependentAnimations(!_settings.GlobalSettings().DisableAnimations());

        // Once the page is actually laid out on the screen, trigger all our
        // startup actions. Things like Panes need to know at least how big the
        // window will be, so they can subdivide that space.
        //
        // _OnFirstLayout will remove this handler so it doesn't get called more than once.
        _layoutUpdatedRevoker = _tabContent.LayoutUpdated(winrt::auto_revoke, { get_weak(), &TerminalPage::_OnFirstLayout });

        _isAlwaysOnTop = _settings.GlobalSettings().AlwaysOnTop();
        _showTabsFullscreen = _settings.GlobalSettings().ShowTabsFullscreen();

        // DON'T set up Toasts/TeachingTips here. They should be loaded and
        // initialized the first time they're opened, in whatever method opens
        // them.

        _tabRow.ShowElevationShield(IsRunningElevated() && _settings.GlobalSettings().ShowAdminShield());

        // Apply the ShowWorkspacesButton theme setting.
        if (const auto theme = _settings.GlobalSettings().CurrentTheme())
        {
            _tabRow.ShowWorkspacesButton(theme.Window() ? theme.Window().ShowWorkspacesButton() : true);
        }

        _adjustProcessPriorityThrottled = std::make_shared<ThrottledFunc<>>(
            DispatcherQueue::GetForCurrentThread(),
            til::throttled_func_options{
                .delay = std::chrono::milliseconds{ 100 },
                .debounce = true,
                .trailing = true,
            },
            [=]() {
                _adjustProcessPriority();
            });
    }

    Windows::UI::Xaml::Automation::Peers::AutomationPeer TerminalPage::OnCreateAutomationPeer()
    {
        return Automation::Peers::FrameworkElementAutomationPeer(*this);
    }

    // Method Description:
    // - This is a bit of trickiness: If we're running unelevated, and the user
    //   passed in only --elevate actions, the we don't _actually_ want to
    //   restore the layouts here. We're not _actually_ about to create the
    //   window. We're simply going to toss the commandlines
    // Arguments:
    // - <none>
    // Return Value:
    // - true if we're not elevated but all relevant pane-spawning actions are elevated
    bool TerminalPage::ShouldImmediatelyHandoffToElevated(const CascadiaSettings& settings) const
    {
        if (_startupActions.empty() || _startupConnection || IsRunningElevated())
        {
            // No point in handing off if we got no startup actions, or we're already elevated.
            // Also, we shouldn't need to elevate handoff ConPTY connections.
            assert(!_startupConnection);
            return false;
        }

        // Check that there's at least one action that's not just an elevated newTab action.
        for (const auto& action : _startupActions)
        {
            // Only new terminal panes will be requesting elevation.
            NewTerminalArgs newTerminalArgs{ nullptr };

            if (action.Action() == ShortcutAction::NewTab)
            {
                const auto& args{ action.Args().try_as<NewTabArgs>() };
                if (args)
                {
                    newTerminalArgs = args.ContentArgs().try_as<NewTerminalArgs>();
                }
                else
                {
                    // This was a nt action that didn't have any args. The default
                    // profile may want to be elevated, so don't just early return.
                }
            }
            else if (action.Action() == ShortcutAction::SplitPane)
            {
                const auto& args{ action.Args().try_as<SplitPaneArgs>() };
                if (args)
                {
                    newTerminalArgs = args.ContentArgs().try_as<NewTerminalArgs>();
                }
                else
                {
                    // This was a nt action that didn't have any args. The default
                    // profile may want to be elevated, so don't just early return.
                }
            }
            else
            {
                // This was not a new tab or split pane action.
                // This doesn't affect the outcome
                continue;
            }

            // It's possible that newTerminalArgs is null here.
            // GetProfileForArgs should be resilient to that.
            const auto profile{ settings.GetProfileForArgs(newTerminalArgs) };
            if (profile.Elevate())
            {
                continue;
            }

            // The profile didn't want to be elevated, and we aren't elevated.
            // We're going to open at least one tab, so return false.
            return false;
        }
        return true;
    }

    // Method Description:
    // - Escape hatch for immediately dispatching requests to elevated windows
    //   when first launched. At this point in startup, the window doesn't exist
    //   yet, XAML hasn't been started, but we need to dispatch these actions.
    //   We can't just go through ProcessStartupActions, because that processes
    //   the actions async using the XAML dispatcher (which doesn't exist yet)
    // - DON'T CALL THIS if you haven't already checked
    //   ShouldImmediatelyHandoffToElevated. If you're thinking about calling
    //   this outside of the one place it's used, that's probably the wrong
    //   solution.
    // Arguments:
    // - settings: the settings we should use for dispatching these actions. At
    //   this point in startup, we hadn't otherwise been initialized with these,
    //   so use them now.
    // Return Value:
    // - <none>
    void TerminalPage::HandoffToElevated(const CascadiaSettings& settings)
    {
        if (_startupActions.empty())
        {
            return;
        }

        // Hookup our event handlers to the ShortcutActionDispatch
        _settings = settings;
        _HookupKeyBindings(_settings.ActionMap());
        _RegisterActionCallbacks();

        for (const auto& action : _startupActions)
        {
            // only process new tabs and split panes. They're all going to the elevated window anyways.
            if (action.Action() == ShortcutAction::NewTab || action.Action() == ShortcutAction::SplitPane)
            {
                _actionDispatch->DoAction(action);
            }
        }
    }

    safe_void_coroutine TerminalPage::_NewTerminalByDrop(const Windows::Foundation::IInspectable&, winrt::Windows::UI::Xaml::DragEventArgs e)
    try
    {
        const auto data = e.DataView();
        if (!data.Contains(StandardDataFormats::StorageItems()))
        {
            co_return;
        }

        const auto weakThis = get_weak();
        const auto items = co_await data.GetStorageItemsAsync();
        const auto strongThis = weakThis.get();
        if (!strongThis)
        {
            co_return;
        }

        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "NewTabByDragDrop",
            TraceLoggingDescription("Event emitted when the user drag&drops onto the new tab button"),
            TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
            TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

        for (const auto& item : items)
        {
            auto directory = item.Path();

            std::filesystem::path path(std::wstring_view{ directory });
            if (!std::filesystem::is_directory(path))
            {
                directory = winrt::hstring{ path.parent_path().native() };
            }

            NewTerminalArgs args;
            args.StartingDirectory(directory);
            _OpenNewTerminalViaDropdown(args);
        }
    }
    CATCH_LOG()

    // Method Description:
    // - This method is called once command palette action was chosen for dispatching
    //   We'll use this event to dispatch this command.
    // Arguments:
    // - command - command to dispatch
    // Return Value:
    // - <none>
    void TerminalPage::_OnDispatchCommandRequested(const IInspectable& sender, const Microsoft::Terminal::Settings::Model::Command& command)
    {
        const auto& actionAndArgs = command.ActionAndArgs();
        _actionDispatch->DoAction(sender, actionAndArgs);
    }

    // Method Description:
    // - This method is called once command palette command line was chosen for execution
    //   We'll use this event to create a command line execution command and dispatch it.
    // Arguments:
    // - command - command to dispatch
    // Return Value:
    // - <none>
    void TerminalPage::_OnCommandLineExecutionRequested(const IInspectable& /*sender*/, const winrt::hstring& commandLine)
    {
        ExecuteCommandlineArgs args{ commandLine };
        ActionAndArgs actionAndArgs{ ShortcutAction::ExecuteCommandline, args };
        _actionDispatch->DoAction(actionAndArgs);
    }

    // Look up a foreground or kept tab by its StableId. Returns
    // nullptr if no tab has that id.
    winrt::com_ptr<Tab> TerminalPage::_FindTabByStableId(const winrt::hstring& stableId) const
    {
        if (stableId.empty())
        {
            return {};
        }
        for (const auto& tab : _RuntimeTabs())
        {
            if (auto tabImpl = _GetTabImpl(tab))
            {
                if (tabImpl->StableId() == stableId)
                {
                    return tabImpl;
                }
            }
        }
        return {};
    }

    winrt::Microsoft::Terminal::Settings::Model::Profile TerminalPage::_SourceTerminalProfileForTab(
        const winrt::com_ptr<Tab>& tab)
    {
        if (const auto sourcePane = _SourceTerminalPaneForTab(tab))
        {
            if (const auto termContent = sourcePane->GetContent().try_as<TerminalApp::TerminalPaneContent>())
            {
                return termContent.GetProfile();
            }
        }
        return nullptr;
    }

    INewContentArgs TerminalPage::_PrepareSplitDirectory(const winrt::com_ptr<Tab>& tab,
                                                         const INewContentArgs& content,
                                                         const bool duplicate)
    {
        const auto original = content.try_as<NewTerminalArgs>();
        if (content && (!original || !original.Type().empty() || original.ContentId() ||
                        original.SessionId() != winrt::guid{} || !original.StartingDirectory().empty()))
        {
            return content;
        }
        NewTerminalArgs args{ original ? original.Copy().as<NewTerminalArgs>() : NewTerminalArgs{} };
        if (duplicate && !original)
        {
            // A cwd-only argument must not turn an in-process duplicate into
            // a new elevated window merely because its profile changed.
            args.Elevate(false);
        }
        const auto activePane = tab ? tab->GetActivePane() : nullptr;
        const auto pane = activePane;
        const auto control = pane ? pane->GetTerminalControl() : nullptr;
        if (!control)
        {
            return args;
        }
        const auto connection = control.Connection().try_as<TerminalConnection::ConptyConnection>();
        const auto sourceCommand = connection ? connection.Commandline() : winrt::hstring{};
        const auto sourceDirectory = connection ? connection.StartingDirectory() : winrt::hstring{};
        const auto targetSettings = duplicate ?
                                        Settings::TerminalSettings::CreateWithProfile(_settings, GetClosestProfileForDuplicationOfProfile(_SourceTerminalProfileForTab(tab))) :
                                        Settings::TerminalSettings::CreateWithNewTerminalArgs(_settings, args);
        const auto targetCommand = wil::ExpandEnvironmentStringsW<std::wstring>(targetSettings.DefaultSettings()->Commandline().c_str());
        winrt::hstring directory;
        if (control.WorkingDirectoryReportedByShell())
        {
            directory = control.WorkingDirectory();
        }
        if (!directory.empty())
        {
            args.StartingDirectory(winrt::hstring{ directory });
        }
        return args;
    }

    // Resolve the effective UI language for wta.
    // Priority: explicit settings.json "language" override → MRT's first
    // preferred language → empty (let
    // wta fall back to sys_locale).
    //
    // Without this, wta uses sys_locale::get_locale() (Windows
    // GetUserDefaultUILanguage), which returns just the UI culture (e.g.
    // "en-US"). The C++ XAML side uses MRT, which walks the preferred UI
    // languages list and may resolve to a different locale (e.g.
    // "zh-Hans-CN" / "zh-CN"). Passing the MRT-resolved language to wta
    // keeps both sides in sync.
    static winrt::hstring _ResolveEffectiveLanguage(
        const winrt::Microsoft::Terminal::Settings::Model::GlobalAppSettings& globals)
    {
        if (const auto lang = globals.Language(); !lang.empty())
        {
            return lang;
        }
        try
        {
            const auto context{ winrt::Windows::ApplicationModel::Resources::Core::ResourceContext::GetForViewIndependentUse() };
            const auto languages = context.Languages();
            if (languages.Size() > 0)
            {
                return languages.GetAt(0);
            }
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION();
        }
        return winrt::hstring{};
    }

    void TerminalPage::_LogSidebarRowFieldsTelemetry(const char* source) const
    {
        if constexpr (Feature_RichTabProviders::IsEnabled())
        {
            if (!::Microsoft::Terminal::RichTab::Provider::ProviderBroker::Instance().VisibleFields(
                    "com.microsoft.intelligent-terminal.git-status"))
            {
                return;
            }
            const auto fields = _SelectedRichTabVisibleFields();
            std::string fieldNames;
            for (const auto field : { "workingDirectory", "repository", "branch", "changes" })
            {
                if (std::find(fields.begin(), fields.end(), field) != fields.end())
                {
                    if (!fieldNames.empty())
                    {
                        fieldNames += ',';
                    }
                    fieldNames += field;
                }
            }
            TraceLoggingWrite(
                g_hTerminalAppProvider,
                "SidebarRowFieldsChanged",
                TraceLoggingString(source, "Source"),
                TraceLoggingDescription("Current sidebar tab metadata field selection"),
                TraceLoggingString(fieldNames.c_str(), "fields"),
                TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
        }
    }
    void TerminalPage::_RaiseConnectionStateEvent(std::string_view paneId,
                                                  std::string_view state,
                                                  std::string_view tabId,
                                                  std::optional<bool> processStarted)
    {
        if (paneId.empty() || state.empty())
        {
            return;
        }

        Json::Value params;
        params["pane_id"] = std::string{ paneId };
        if (!tabId.empty())
        {
            params["tab_id"] = std::string{ tabId };
        }
        params["state"] = std::string{ state };
        if (processStarted.has_value())
        {
            params["process_started"] = *processStarted;
        }
        _RaiseProtocolEvent("connection_state", params);
    }

    bool TerminalPage::_TryRaiseTerminalEndStateEvent(std::string_view paneId,
                                                      std::string_view state,
                                                      std::string_view tabId,
                                                      std::optional<bool> processStarted)
    {
        if (paneId.empty() || (state != "closed" && state != "failed"))
        {
            return false;
        }
        if (_receivingContentTransfer && _receivingContentTransfer->sessionIds.contains(std::string{ paneId }))
        {
            return false;
        }

        if (!_panesWithEmittedTerminalEndState.emplace(std::string{ paneId }).second)
        {
            return false;
        }

        _RaiseConnectionStateEvent(paneId, state, tabId, processStarted);
        return true;
    }
    // Method Description:
    // - This method is called once on startup, on the first LayoutUpdated event.
    //   We'll use this event to know that we have an ActualWidth and
    //   ActualHeight, so we can now attempt to process our list of startup
    //   actions.
    // - We'll remove this event handler when the event is first handled.
    // - If there are no startup actions, we'll open a single tab with the
    //   default profile.
    // Arguments:
    // - <unused>
    // Return Value:
    // - <none>
    void TerminalPage::_OnFirstLayout(const IInspectable& /*sender*/, const IInspectable& /*eventArgs*/)
    {
        if (!_startupKeptGroups.empty())
        {
            if ((_tabContent.ActualWidth() <= 0 && ActualWidth() <= 0) ||
                (_tabContent.ActualHeight() <= 0 && ActualHeight() <= 0))
            {
                return;
            }
            _layoutUpdatedRevoker.revoke();
            _startupState = StartupState::InStartup;
            _TryCompleteStartupTransfer();
            return;
        }

        // Only let this succeed once.
        _layoutUpdatedRevoker.revoke();

        // This event fires every time the layout changes, but it is always the
        // last one to fire in any layout change chain. That gives us great
        // flexibility in finding the right point at which to initialize our
        // renderer (and our terminal). Any earlier than the last layout update
        // and we may not know the terminal's starting size.
        if (_startupState == StartupState::NotInitialized)
        {
            _startupState = StartupState::InStartup;
            if (_startupTransferId)
            {
                _TryCompleteStartupTransfer();
                return;
            }

            if (_startupConnection)
            {
                CreateTabFromConnection(std::move(_startupConnection));
            }
            else if (!_startupActions.empty())
            {
                ProcessStartupActions(std::move(_startupActions));
            }

            _CompleteInitialization();
        }
    }

    void TerminalPage::ContentTransferReceiverReady()
    {
        _transferReceiverReady = true;
        _TryCompleteStartupTransfer();
    }

    void TerminalPage::_TryCompleteStartupTransfer()
    {
        if (!_startupKeptGroups.empty() && _transferReceiverReady && _startupState == StartupState::InStartup)
        {
            if (_restoringStartupKeptGroups)
            {
                return;
            }
            _restoringStartupKeptGroups = true;
            auto rollback = wil::scope_exit([&]() noexcept { _restoringStartupKeptGroups = false; });
            // LayoutUpdated can run before the new island's layout has settled.
            // Match ordinary startup replay by executing on a later UI turn.
            Dispatcher().RunAsync(CoreDispatcherPriority::Low, [weak = get_weak()]() {
                if (const auto self = weak.get(); self && !self->_windowPanesShutdown)
                {
                    if ((self->_tabContent.ActualWidth() <= 0 && self->ActualWidth() <= 0) ||
                        (self->_tabContent.ActualHeight() <= 0 && self->ActualHeight() <= 0))
                    {
                        self->_restoringStartupKeptGroups = false;
                        self->_layoutUpdatedRevoker = self->_tabContent.LayoutUpdated(winrt::auto_revoke, { self->get_weak(), &TerminalPage::_OnFirstLayout });
                        return;
                    }
                    self->_layoutUpdatedRevoker.revoke();
                    const auto groups = std::exchange(self->_startupKeptGroups, {});
                    const auto manager = winrt::get_self<ContentManager>(self->_manager);
                    std::vector<winrt::guid> selectionCandidates;
                    for (const auto& groupId : groups)
                    {
                        if (manager->WasKeptGroupSelectedOnWindowClose(groupId))
                        {
                            selectionCandidates.push_back(groupId);
                        }
                    }
                    for (const auto& groupId : groups)
                    {
                        const auto candidate = std::ranges::find(selectionCandidates, groupId);
                        const auto stableId = winrt::to_hstring(groupId);
                        const auto existingTab = candidate != selectionCandidates.end() ? self->_FindTabByStableId(stableId) : nullptr;
                        const bool alreadyPresent = existingTab && self->_GetTabIndex(*existingTab).has_value();
                        bool restored = false;
                        bool restoreThrew = false;
                        try
                        {
                            restored = self->RestoreKeptGroup(groupId);
                        }
                        catch (...)
                        {
                            restoreThrew = true;
                            LOG_CAUGHT_EXCEPTION();
                        }
                        // Notifications may throw after commit. Only a newly attached,
                        // consumed group can restore this batch's window selection.
                        if (candidate != selectionCandidates.end() &&
                            (alreadyPresent || (!restored && !restoreThrew) ||
                             self->_manager.KeptGroupOwner(groupId) || !self->_FindTabByStableId(stableId)))
                        {
                            selectionCandidates.erase(candidate);
                        }
                    }
                    for (const auto& groupId : selectionCandidates)
                    {
                        if (const auto tab = self->_FindTabByStableId(winrt::to_hstring(groupId)))
                        {
                            if (const auto index = self->_GetTabIndex(*tab))
                            {
                                self->_SelectTab(*index);
                                break;
                            }
                        }
                    }
                    self->_restoringStartupKeptGroups = false;
                    self->_CompleteInitialization();
                }
            });
            rollback.release();
            return;
        }
        if (_startupTransferId && _transferReceiverReady && _startupState == StartupState::InStartup)
        {
            // Both layout and host registration must precede the acknowledgement:
            // committing may close the source's last tab and its entire AppHost.
            const auto transferId = std::exchange(_startupTransferId, 0);
            AttachContent(winrt::single_threaded_vector<ActionAndArgs>(std::move(_startupActions)), 0, transferId);
            _CompleteInitialization();
        }
    }

    // Which visual edge the vertical rail occupies: the sidebarSide setting
    // XOR the RTL locale mirroring (RTL flips the grid's rendering, so
    // "right" in RTL means the setting's "left").
    bool TerminalPage::_RailOnRight() const noexcept
    {
        return (_settings.GlobalSettings().SidebarSide() == SidebarSide::Right) != _isRightToLeft;
    }

    void TerminalPage::_UpdateRailOnRightFlag()
    {
        _railOnRight = _RailOnRight();
        // agentrail sidebar-side: notify the window titlebar (and any other
        // listeners) that the rail edge changed.
        SetRailSide.raise(*this, _railOnRight);
    }

    void TerminalPage::_SetVerticalRailColumnWidth(const double width)
    {
        const auto railLength = GridLengthHelper::FromValueAndType(width, GridUnitType::Pixel);
        const auto contentLength = GridLengthHelper::FromValueAndType(1, GridUnitType::Star);
        VerticalRailColumn().Width(_railOnRight ? contentLength : railLength);
        TrailingColumn().Width(_railOnRight ? railLength : contentLength);
    }

    // Spec A §5.1: give the vertical rail its column width and re-anchor
    // the primary content children on the opposite side.
    void TerminalPage::_ApplyVerticalLayoutReshape(const bool initializeWidth)
    {
        if (!_isVerticalLayout)
        {
            return;
        }

        if (initializeWidth)
        {
            // Spec A §5.2: rail width comes from settings (default 220, clamped
            // 180..480). Persisted on drag-end via _OnRailSplitterPointerReleased.
            const double persistedWidth = static_cast<double>(_settings.GlobalSettings().TabLayoutVerticalWidth());
            _verticalRailWidth = std::clamp(persistedWidth, railMin, railMax);
        }
        _SetVerticalRailColumnWidth(_verticalRailWidth);
        // agentrail sidebar-side: sync the chrome's mirrored readout fallback
        // before anything builds or hosts the chrome.
        winrt::get_self<implementation::TabRowControl>(_tabRow)->SetRailSide(_railOnRight);
        const uint32_t railColumn = _railOnRight ? 1 : 0;
        const uint32_t contentColumn = _railOnRight ? 0 : 1;

        Grid::SetRow(_tabStrip, 0);
        Grid::SetRowSpan(_tabStrip, 4);
        Grid::SetColumn(_tabStrip, railColumn);
        Grid::SetColumnSpan(_tabStrip, 1);

        Grid::SetColumn(InfoBarsPanel(), contentColumn);
        Grid::SetColumnSpan(InfoBarsPanel(), 1);

        Grid::SetColumn(_tabContent, contentColumn);
        Grid::SetColumnSpan(_tabContent, 1);

        _InstallVerticalRailSplitter();
    }

    void TerminalPage::_ApplyHorizontalLayoutReshape()
    {
        _CancelRailSplitterDrag();
        _SetVerticalRailColumnWidth(0);

        Grid::SetRow(_tabRow, 0);
        Grid::SetRowSpan(_tabRow, 1);
        Grid::SetColumn(_tabRow, 0);
        Grid::SetColumnSpan(_tabRow, 2);

        Grid::SetColumn(InfoBarsPanel(), 0);
        Grid::SetColumnSpan(InfoBarsPanel(), 2);

        Grid::SetColumn(_tabContent, 0);
        Grid::SetColumnSpan(_tabContent, 2);

        if (_verticalRailSplitter)
        {
            _verticalRailSplitter.IsHitTestVisible(false);
            _verticalRailSplitter.Visibility(Visibility::Collapsed);
        }

        _tabStrip.Visibility(Visibility::Collapsed);
        _tabRow.Visibility(Visibility::Visible);
    }

    void TerminalPage::_UpdateTabLayoutHost()
    {
        {
            std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
            log << L"UTLH isV=" << (_isVerticalLayout ? 1 : 0)
                << L" hasHost=" << (_hasTitlebarHost ? 1 : 0)
                << L" vContent=" << (winrt::get_self<implementation::TabRowControl>(_tabRow)->VerticalTitleBarContent() ? 1 : 0)
                << L"\n";
        }
        // agentrail sidebar-side: the titlebar host subscribes during window
        // construction, but the page may raise its first side notice before
        // that; re-announce here so the hosted titlebar is always in sync.
        SetRailSide.raise(*this, _railOnRight);
        // agentrail: the ⇄/◧/▭ titlebar buttons exist only in vertical layout.
        ChromeButtonsVisibilityChanged.raise(*this, _isVerticalLayout);
        _tabStrip.TopChromeContent(nullptr);
        if (_hasTitlebarHost)
        {
            SetTitleBarContent.raise(*this, nullptr);
        }

        uint32_t rootIndex = 0;
        const bool tabRowInRoot = Root().Children().IndexOf(_tabRow, rootIndex);

        if (_isVerticalLayout)
        {
            if (tabRowInRoot)
            {
                Root().Children().RemoveAt(rootIndex);
            }
            _tabStrip.Visibility(Visibility::Visible);

            if (const auto content = winrt::get_self<implementation::TabRowControl>(_tabRow)->VerticalTitleBarContent())
            {
                if (_hasTitlebarHost && !_verticalTitlebarKeyHandlerInstalled)
                {
                    // Hosted chrome is detached from TabRow, so its keys cannot reach TabRow.KeyUp.
                    content.KeyDown({ get_weak(), &TerminalPage::_KeyDownHandler });
                    _verticalTitlebarKeyHandlerInstalled = true;
                }
                if (_hasTitlebarHost)
                {
                    SetTitleBarContent.raise(*this, content);
                }
                else
                {
                    _tabStrip.TopChromeContent(content);
                }
            }
        }
        else if (_hasTitlebarHost)
        {
            _tabStrip.Visibility(Visibility::Collapsed);
            if (tabRowInRoot)
            {
                Root().Children().RemoveAt(rootIndex);
            }
            SetTitleBarContent.raise(*this, _tabRow);
        }
        else if (!tabRowInRoot)
        {
            _tabStrip.Visibility(Visibility::Collapsed);
            Root().Children().Append(_tabRow);
        }
    }

    void TerminalPage::_RequestTabLayoutChange(const TabLayout targetLayout)
    {
        const auto globals = _settings.GlobalSettings();
        const bool hadTabLayout = globals.HasTabLayout();
        const auto previousTabLayout = globals.TabLayout();

        globals.TabLayout(targetLayout);

        bool saved = false;
        try
        {
            saved = _settings.WriteSettingsToDisk();
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION();
        }

        if (!saved)
        {
            if (hadTabLayout)
            {
                globals.TabLayout(previousTabLayout);
            }
            else
            {
                globals.ClearTabLayout();
            }

            auto warnings = winrt::single_threaded_vector<SettingsLoadWarnings>();
            warnings.Append(SettingsLoadWarnings::FailedToWriteToSettings);
            ShowLoadWarningsDialog.raise(*this, warnings.GetView());
            return;
        }

        if (!_ApplyTabLayout(targetLayout))
        {
            if (const auto infoBar = FindName(L"TabLayoutRestartInfoBar").try_as<MUX::Controls::InfoBar>())
            {
                infoBar.IsOpen(true);
            }
        }
    }

    bool TerminalPage::_ApplyTabLayout(const TabLayout targetLayout)
    {
        const bool targetVertical = targetLayout == TabLayout::Vertical;
        if (_changingTabLayout)
        {
            _pendingTabLayout = targetLayout;
            return true;
        }

        if (targetVertical == _isVerticalLayout)
        {
            _pendingTabLayout.reset();
            if (const auto infoBar = FindName(L"TabLayoutRestartInfoBar").try_as<MUX::Controls::InfoBar>())
            {
                infoBar.IsOpen(false);
            }
            return true;
        }

        if (_rearranging || _receivingContentTransfer)
        {
            _pendingTabLayout = targetLayout;
            return true;
        }

        _changingTabLayout = true;
        ++_tabLayoutGeneration;
        _tabLayoutTransitionTarget = targetLayout;
        _tabLayoutTransitionPreviousVertical = _isVerticalLayout;
        _tabLayoutTransitionSelectedItem = _selectedTabItem();
        _pendingTabLayout.reset();

        try
        {
            if (const auto tip = SidebarIntroductionTip(); tip && tip.IsOpen())
            {
                _OnSidebarIntroductionPresented();
                _ReleaseSidebarIntroduction(false);
                tip.IsOpen(false);
            }
            if (_newTabButton && _newTabButton.Flyout())
            {
                _newTabButton.Flyout().Hide();
            }
            if (_workspaceFlyout)
            {
                _workspaceFlyout.Hide();
            }
            _DismissTabContextMenus();
            _CancelRailSplitterDrag();
            _tabItemMiddleClickPointerEntered.revoke();
            _tabItemMiddleClickPointerExited.revoke();
            _tabItemMiddleClickPointerCaptureLost.revoke();

            if (_tabLayoutTransitionPreviousVertical)
            {
                _tabStrip.IsRailCollapsed(false);
            }
            _tabStrip.TopChromeContent(nullptr);

            winrt::get_self<implementation::TabStrip>(_tabStrip)->SetVerticalPresentation(targetVertical);

            const auto source = _tabLayoutTransitionPreviousVertical ?
                                    _tabStrip.TabItems().as<Windows::Foundation::Collections::IVector<IInspectable>>() :
                                    _tabView.TabItems();
            source.Clear();

            // With no tabs to move, complete before startup can insert a
            // tab into the old layout and lose its selection during the switch.
            if (_tabs.Size() == 0)
            {
                _CompleteTabLayoutChange(_tabLayoutGeneration);
                return _isVerticalLayout == targetVertical;
            }

            const auto generation = _tabLayoutGeneration;
            Dispatcher().RunAsync(CoreDispatcherPriority::Low, [weakThis{ get_weak() }, generation]() {
                if (const auto page = weakThis.get())
                {
                    page->_CompleteTabLayoutChange(generation);
                }
            });
            return true;
        }
        catch (...)
        {
            const auto hr = wil::ResultFromCaughtException();
            LOG_HR(hr);
            std::string rollbackStage;
            try
            {
                _RebuildTabLayout(_tabLayoutTransitionPreviousVertical, _tabLayoutTransitionSelectedItem, rollbackStage);
            }
            catch (...)
            {
                const auto rollbackHr = wil::ResultFromCaughtException();
                LOG_HR(rollbackHr);
            }
            _changingTabLayout = false;
            _tabLayoutTransitionTarget.reset();
            _tabLayoutTransitionSelectedItem = nullptr;
            _ApplyTabListProjection();
            _ApplyPendingPinRequest();
            return false;
        }
    }

    void TerminalPage::_RebuildTabLayout(const bool vertical, const IInspectable& selectedItem, std::string& stage)
    {
        winrt::get_self<implementation::TabStrip>(_tabStrip)->SetVerticalPresentation(vertical);

        std::vector<IInspectable> canonicalItems;
        canonicalItems.reserve(_tabs.Size());
        for (const auto& tab : _tabs)
        {
            canonicalItems.emplace_back(tab.TabViewItem());
        }

        const auto horizontalItems = _tabView.TabItems();
        const auto verticalItems = _tabStrip.TabItems();

        stage = "clear collections";
        horizontalItems.Clear();
        verticalItems.Clear();

        stage = "switch TabRow layout";
        _tabRow.IsVerticalLayout(vertical);
        _isVerticalLayout = vertical;
        _newTabButton = vertical ? _verticalNewTabButton : _horizontalNewTabButton;

        stage = "append tab items";
        auto destination = vertical ?
                               verticalItems.as<Windows::Foundation::Collections::IVector<IInspectable>>() :
                               horizontalItems;
        for (const auto& item : canonicalItems)
        {
            destination.Append(item);
        }
        if (vertical)
        {
            for (const auto& tab : _tabs)
            {
                _RefreshTabStripPaneItems(_GetTabImpl(tab));
            }
        }

        stage = "reshape page";
        if (vertical)
        {
            _ApplyVerticalLayoutReshape(false);
            _tabStrip.IsRailCollapsed(_isVerticalRailCollapsed);
        }
        else
        {
            _ApplyHorizontalLayoutReshape();
        }

        stage = "update layout host";
        _UpdateTabLayoutHost();
        if (selectedItem)
        {
            const auto selectedIndex = std::ranges::find_if(canonicalItems, [&](const auto& item) {
                return winrt::get_abi(item) == winrt::get_abi(selectedItem);
            });
            if (selectedIndex != canonicalItems.end())
            {
                stage = "restore selected item";
                const auto index = gsl::narrow_cast<int32_t>(std::distance(canonicalItems.begin(), selectedIndex));
                if (vertical)
                {
                    if (winrt::get_abi(_tabStrip.SelectedItem()) != winrt::get_abi(selectedItem))
                    {
                        _tabStrip.SelectedItem(selectedItem);
                    }
                }
                else if (winrt::get_abi(_tabView.SelectedItem()) != winrt::get_abi(selectedItem))
                {
                    _tabView.SelectedIndex(index);
                }
            }
        }

        stage = "update tab direction labels";
        for (const auto& tab : _tabs)
        {
            if (const auto tabImpl = _GetTabImpl(tab))
            {
                tabImpl->SetVerticalTabLayout(vertical);
            }
        }

        stage = "update close buttons";
        _updateAllTabCloseButtons();
        stage = "update tab visibility";
        _UpdateTabView();
        _ApplyTabListProjection();
        stage = "update theme";
        _updateThemeColors();
    }

    void TerminalPage::_CompleteTabLayoutChange(const uint64_t generation)
    {
        if (!_changingTabLayout ||
            generation != _tabLayoutGeneration ||
            !_tabLayoutTransitionTarget)
        {
            return;
        }

        const bool targetVertical = *_tabLayoutTransitionTarget == TabLayout::Vertical;
        const bool previousVertical = _tabLayoutTransitionPreviousVertical;
        const auto selectedItem = _tabLayoutTransitionSelectedItem;

        std::string stage;

        bool succeeded = false;
        try
        {
            _RebuildTabLayout(targetVertical, selectedItem, stage);
            succeeded = true;
        }
        catch (...)
        {
            const auto hr = wil::ResultFromCaughtException();
            LOG_HR(hr);
            try
            {
                stage = "rollback";
                _RebuildTabLayout(previousVertical, selectedItem, stage);
            }
            catch (...)
            {
                const auto rollbackHr = wil::ResultFromCaughtException();
                LOG_HR(rollbackHr);
            }
        }

        if (succeeded && !targetVertical)
        {
            _UnpinAllTabs();
            _ClearTabSearch();
        }

        _changingTabLayout = false;
        _tabLayoutTransitionTarget.reset();
        _tabLayoutTransitionSelectedItem = nullptr;
        _ApplyTabListProjection();
        _ApplyPendingPinRequest();

        if (const auto infoBar = FindName(L"TabLayoutRestartInfoBar").try_as<MUX::Controls::InfoBar>())
        {
            infoBar.IsOpen(!succeeded);
        }

        if (_pendingTabLayout)
        {
            Dispatcher().RunAsync(CoreDispatcherPriority::Low, [weakThis{ get_weak() }]() {
                if (const auto page = weakThis.get())
                {
                    page->_ApplyPendingTabLayout();
                }
            });
        }
    }

    void TerminalPage::_ApplyPendingTabLayout()
    {
        if (!_pendingTabLayout || _changingTabLayout || _rearranging || _receivingContentTransfer)
        {
            return;
        }

        const auto target = *_pendingTabLayout;
        _pendingTabLayout.reset();
        if (!_ApplyTabLayout(target))
        {
            if (const auto infoBar = FindName(L"TabLayoutRestartInfoBar").try_as<MUX::Controls::InfoBar>())
            {
                infoBar.IsOpen(true);
            }
        }
    }

    // Spec A §5.2: hand-rolled splitter mirroring the Pane splitter idiom
    // (Pane.cpp:3704). It lives in the content column and straddles the rail
    // boundary. Transparent Background keeps it visually hidden while still
    // receiving pointer hit-tests.
    void TerminalPage::_InstallVerticalRailSplitter()
    {
        if (!_verticalRailSplitter)
        {
            _verticalRailSplitter = Controls::Border{};
            _verticalRailSplitter.Background(Media::SolidColorBrush{ Windows::UI::Colors::Transparent() });
            _verticalRailSplitter.IsHitTestVisible(true);
            _verticalRailSplitter.Width(8.0);
            _verticalRailSplitter.VerticalAlignment(VerticalAlignment::Stretch);

            _verticalRailSplitter.PointerEntered({ this, &TerminalPage::_OnRailSplitterPointerEntered });
            _verticalRailSplitter.PointerExited({ this, &TerminalPage::_OnRailSplitterPointerExited });
            _verticalRailSplitter.PointerPressed({ this, &TerminalPage::_OnRailSplitterPointerPressed });
            _verticalRailSplitter.PointerMoved({ this, &TerminalPage::_OnRailSplitterPointerMoved });
            _verticalRailSplitter.PointerReleased({ this, &TerminalPage::_OnRailSplitterPointerReleased });
            _verticalRailSplitter.PointerCaptureLost({ this, &TerminalPage::_OnRailSplitterPointerCaptureLost });
            _verticalRailSplitter.PointerCanceled({ this, &TerminalPage::_OnRailSplitterPointerCaptureLost });

            Root().Children().Append(_verticalRailSplitter);
        }

        constexpr double half = 4.0;
        _verticalRailSplitter.HorizontalAlignment(_railOnRight ? HorizontalAlignment::Right : HorizontalAlignment::Left);
        _verticalRailSplitter.Margin(_railOnRight ? Thickness{ 0, 0, -half, 0 } : Thickness{ -half, 0, 0, 0 });
        Grid::SetColumn(_verticalRailSplitter, _railOnRight ? 0 : 1);
        Grid::SetRow(_verticalRailSplitter, 0);
        Grid::SetRowSpan(_verticalRailSplitter, 4);
    }

    static bool _IsVisibleControlInSubtree(const WUX::Controls::Control& control, const DependencyObject& root)
    {
        if (!control || !root || !control.IsEnabled() || !control.IsLoaded() ||
            control.ActualWidth() <= 0 || control.ActualHeight() <= 0)
        {
            return false;
        }
        for (auto element = control.as<DependencyObject>(); element; element = Media::VisualTreeHelper::GetParent(element))
        {
            if (const auto visual = element.try_as<UIElement>(); visual && visual.Visibility() != Visibility::Visible)
            {
                return false;
            }
            if (element == root)
            {
                return true;
            }
        }
        return false;
    }

    static void _AppendSplitSidebarControls(const DependencyObject& element,
                                            const DependencyObject& row,
                                            std::vector<WUX::Controls::Control>& controls)
    {
        if (const auto named = element.try_as<FrameworkElement>())
        {
            if (const auto name = named.Name();
                name == L"TabGroupToggleButton" || name == L"PaneActivateButton")
            {
                if (const auto control = named.try_as<WUX::Controls::Control>();
                    control && control.IsTabStop() && _IsVisibleControlInSubtree(control, row))
                {
                    controls.push_back(control);
                }
            }
        }
        for (int32_t index = 0; index < Media::VisualTreeHelper::GetChildrenCount(element); ++index)
        {
            _AppendSplitSidebarControls(Media::VisualTreeHelper::GetChild(element, index), row, controls);
        }
    }

    static WUX::Controls::ListViewItem _FocusedSidebarRow(const DependencyObject& focused,
                                                           const WUX::Controls::ListView& list)
    {
        for (auto element = focused; element && element != list; element = Media::VisualTreeHelper::GetParent(element))
        {
            if (const auto row = element.try_as<WUX::Controls::ListViewItem>())
            {
                return row;
            }
        }
        return nullptr;
    }

    bool TerminalPage::_IsVisibleSidebarControl(const WUX::Controls::Control& control) const
    {
        const auto titlebar = _tabRow ?
                                  winrt::get_self<implementation::TabRowControl>(_tabRow)->VerticalTitleBarContent() :
                                  nullptr;
        return _IsVisibleControlInSubtree(control, _tabStrip) ||
               _IsVisibleControlInSubtree(control, titlebar);
    }

    WUX::Controls::Control TerminalPage::_SidebarFocusedControl() const
    {
        if (_tabRow)
        {
            const auto railToggle = winrt::get_self<implementation::TabRowControl>(_tabRow)->VerticalRailToggleButton();
            if (railToggle && railToggle.FocusState() != FocusState::Unfocused)
            {
                return railToggle;
            }
        }
        if (const auto root = _tabStrip ? _tabStrip.XamlRoot() : nullptr)
        {
            const auto focused = WUX::Input::FocusManager::GetFocusedElement(root);
            for (auto element = focused.try_as<DependencyObject>(); element; element = Media::VisualTreeHelper::GetParent(element))
            {
                if (element == _tabStrip)
                {
                    return focused.try_as<WUX::Controls::Control>();
                }
            }
        }
        return nullptr;
    }

    bool TerminalPage::_FocusSidebarShellPaneStop()
    {
        if (const auto pane = _SourceTerminalPaneForTab(_GetFocusedTabImpl(), true))
        {
            const auto shell = pane->GetTerminalControl();
            if (shell && _IsVisibleControlInSubtree(shell, _tabContent))
            {
                const auto root = pane->GetRootElement();
                if (const auto parent = _sidebarPaneFocusStop.Parent().try_as<WUX::Controls::Grid>(); parent != root)
                {
                    if (parent)
                    {
                        uint32_t index;
                        if (parent.Children().IndexOf(_sidebarPaneFocusStop, index))
                        {
                            parent.Children().RemoveAt(index);
                        }
                    }
                    root.Children().Append(_sidebarPaneFocusStop);
                    root.UpdateLayout();
                }
                _sidebarPaneFocusShell = winrt::make_weak(shell);
                _sidebarPaneFocusStop.IsTabStop(true);
                if (_sidebarPaneFocusStop.Focus(FocusState::Keyboard))
                {
                    return true;
                }
                _sidebarPaneFocusStop.IsTabStop(false);
            }
        }
        return false;
    }

    void TerminalPage::_SidebarF6FocusKeyDown(const IInspectable&, const WUX::Input::KeyRoutedEventArgs& e)
    {
        if (!_isVerticalLayout || !_isVerticalRailVisible ||
            e.Handled() || e.OriginalKey() != Windows::System::VirtualKey::F6)
        {
            return;
        }

        const auto window = Windows::UI::Core::CoreWindow::GetForCurrentThread();
        if (!window)
        {
            return;
        }
        constexpr auto down = Windows::UI::Core::CoreVirtualKeyStates::Down;
        if (WI_IsFlagSet(window.GetKeyState(Windows::System::VirtualKey::Control), down) ||
            WI_IsFlagSet(window.GetKeyState(Windows::System::VirtualKey::Menu), down) ||
            WI_IsFlagSet(window.GetKeyState(Windows::System::VirtualKey::LeftWindows), down) ||
            WI_IsFlagSet(window.GetKeyState(Windows::System::VirtualKey::RightWindows), down))
        {
            return;
        }

        const auto shift = WI_IsFlagSet(window.GetKeyState(Windows::System::VirtualKey::Shift), down);
        if (const auto actionMap = _settings.ActionMap())
        {
            const KeyChord chord{ false, false, shift, false, VK_F6, gsl::narrow_cast<int32_t>(e.KeyStatus().ScanCode) };
            if (actionMap.GetActionByKeyChord(chord) || actionMap.IsKeyChordExplicitlyUnbound(chord))
            {
                return;
            }
        }

        const auto toggle = winrt::get_self<implementation::TabRowControl>(_tabRow)->VerticalRailToggleButton();
        const auto focused = WUX::Input::FocusManager::GetFocusedElement(_tabStrip.XamlRoot());
        const auto tabStrip = winrt::get_self<implementation::TabStrip>(_tabStrip);
        const auto list = tabStrip->ItemsList();
        bool inList = false;
        for (auto element = focused.try_as<DependencyObject>(); element; element = Media::VisualTreeHelper::GetParent(element))
        {
            if (element == list)
            {
                inList = true;
                break;
            }
        }

        if (shift)
        {
            if (focused == _sidebarPaneFocusStop)
            {
                e.Handled(tabStrip->FocusActiveSidebarTab() || toggle.Focus(FocusState::Keyboard));
            }
            else if (focused == toggle)
            {
                e.Handled(_FocusSidebarShellPaneStop() || tabStrip->FocusActiveSidebarTab());
            }
            else
            {
                e.Handled(toggle.Focus(FocusState::Keyboard));
            }
        }
        else if (focused == _sidebarPaneFocusStop)
        {
            e.Handled(toggle.Focus(FocusState::Keyboard));
        }
        else if (inList)
        {
        }
        else if (focused == toggle || _IsVisibleSidebarControl(focused.try_as<WUX::Controls::Control>()))
        {
            e.Handled(tabStrip->FocusActiveSidebarTab() || _FocusSidebarShellPaneStop());
        }
        else
        {
            e.Handled(tabStrip->FocusActiveSidebarTab() || toggle.Focus(FocusState::Keyboard));
        }
    }

    void TerminalPage::_SidebarTabFocusKeyDown(const IInspectable&, const WUX::Input::KeyRoutedEventArgs& e)
    {
        if (!_isVerticalLayout || !_isVerticalRailVisible || _isVerticalRailCollapsed ||
            e.Handled() || e.OriginalKey() != Windows::System::VirtualKey::Tab)
        {
            return;
        }

        const auto window = Windows::UI::Core::CoreWindow::GetForCurrentThread();
        if (!window)
        {
            return;
        }
        constexpr auto down = Windows::UI::Core::CoreVirtualKeyStates::Down;
        if (WI_IsFlagSet(window.GetKeyState(Windows::System::VirtualKey::Control), down) ||
            WI_IsFlagSet(window.GetKeyState(Windows::System::VirtualKey::Menu), down))
        {
            return;
        }

        const auto toggle = winrt::get_self<implementation::TabRowControl>(_tabRow)->VerticalRailToggleButton();
        const auto last = WUX::Input::FocusManager::FindLastFocusableElement(_tabStrip).try_as<WUX::Controls::Control>();
        if (!toggle)
        {
            return;
        }

        const auto focused = WUX::Input::FocusManager::GetFocusedElement(_tabStrip.XamlRoot());
        const auto shift = WI_IsFlagSet(window.GetKeyState(Windows::System::VirtualKey::Shift), down);
        const auto list = winrt::get_self<implementation::TabStrip>(_tabStrip)->ItemsList();
        const auto focusLastSidebarStop = [&]() {
            if (!winrt::get_self<implementation::TabStrip>(_tabStrip)->FocusLastSidebarStop())
            {
                return false;
            }
            const auto row = _FocusedSidebarRow(WUX::Input::FocusManager::GetFocusedElement(_tabStrip.XamlRoot()).try_as<DependencyObject>(), list);
            if (row)
            {
                std::vector<WUX::Controls::Control> controls;
                _AppendSplitSidebarControls(row, row, controls);
                if (!controls.empty())
                {
                    return controls.back().Focus(FocusState::Keyboard) || row.Focus(FocusState::Keyboard);
                }
            }
            return true;
        };
        if (shift && toggle.FocusState() != FocusState::Unfocused)
        {
            e.Handled(_FocusSidebarShellPaneStop() ||
                      focusLastSidebarStop());
        }
        else if (shift && focused == _sidebarPaneFocusStop)
        {
            e.Handled(focusLastSidebarStop());
        }
        else if (!shift && focused == _sidebarPaneFocusStop)
        {
            e.Handled(toggle.Focus(FocusState::Keyboard));
        }
        else
        {
            const auto row = _FocusedSidebarRow(focused.try_as<DependencyObject>(), list);
            if (row)
            {
                std::vector<WUX::Controls::Control> controls;
                _AppendSplitSidebarControls(row, row, controls);
                const auto current = std::find(controls.begin(), controls.end(), focused.try_as<WUX::Controls::Control>());
                if (shift && current != controls.end())
                {
                    e.Handled(current == controls.begin() ?
                                  row.Focus(FocusState::Keyboard) :
                                  (current - 1)->Focus(FocusState::Keyboard));
                    return;
                }
                if (!shift && !controls.empty() && focused == row)
                {
                    e.Handled(controls.front().Focus(FocusState::Keyboard));
                    return;
                }
                if (!shift && current != controls.end() && current + 1 != controls.end())
                {
                    e.Handled((*(current + 1)).Focus(FocusState::Keyboard));
                    return;
                }
            }
            if (!shift)
            {
                for (auto element = focused.try_as<DependencyObject>(); element; element = Media::VisualTreeHelper::GetParent(element))
                {
                    if (element == list || element == last)
                    {
                        e.Handled(_FocusSidebarShellPaneStop() ||
                                  toggle.Focus(FocusState::Keyboard));
                        break;
                    }
                }
            }
        }
    }

    bool TerminalPage::_TryFocusSidebarInput(const TermControl& control)
    {
        try
        {
            return _IsVisibleControlInSubtree(control, _tabContent) && control.Focus(FocusState::Programmatic);
        }
        catch (const winrt::hresult_error& error)
        {
            LOG_HR(error.code());
            return false;
        }
    }

    void TerminalPage::_FocusSidebarTerminalFallback()
    {
        if (_TryFocusSidebarInput(_GetActiveControl()))
        {
            return;
        }
        const auto tab = _GetFocusedTabImpl();
        const auto preferred = _SourceTerminalPaneForTab(tab);
        if (preferred && _TryFocusSidebarInput(preferred->GetTerminalControl()))
        {
            return;
        }
        if (const auto root = tab ? tab->GetRootPane() : nullptr)
        {
            root->WalkTree([&](const std::shared_ptr<Pane>& pane) {
                return pane->GetContent().try_as<TerminalApp::TerminalPaneContent>() &&
                       _TryFocusSidebarInput(pane->GetTerminalControl());
            });
        }
    }

    static KeyChord _GetEffectiveKeyBindingForAction(const ActionMap& actionMap, const ShortcutAction action)
    {
        Command selectedCommand{ nullptr };
        KeyChord selectedChord{ nullptr };
        for (const auto& command : actionMap.AllCommands())
        {
            if (!command || !command.ActionAndArgs() || command.ActionAndArgs().Action() != action)
            {
                continue;
            }
            auto chord = actionMap.GetKeyBindingForAction(command.ID());
            const auto resolved = chord ? actionMap.GetActionByKeyChord(chord) : nullptr;
            if (!resolved || resolved.ID() != command.ID())
            {
                chord = nullptr;
                for (const auto& candidate : actionMap.AllKeyBindingsForAction(command.ID()))
                {
                    const auto effective = actionMap.GetActionByKeyChord(candidate);
                    if (effective && effective.ID() == command.ID() &&
                        (!chord || KeyChordSerialization::ToString(candidate) < KeyChordSerialization::ToString(chord)))
                    {
                        chord = candidate;
                    }
                }
            }
            if (!chord)
            {
                continue;
            }
            const auto isUserCommand = command.Origin() == OriginTag::User;
            const auto selectedIsUserCommand = selectedCommand && selectedCommand.Origin() == OriginTag::User;
            if (!selectedCommand || (isUserCommand && !selectedIsUserCommand) ||
                (isUserCommand == selectedIsUserCommand && command.ID() < selectedCommand.ID()))
            {
                selectedCommand = command;
                selectedChord = chord;
            }
        }
        return selectedChord;
    }

    void TerminalPage::_SetVerticalRailVisibility(const bool visible)
    {
        if (!_isVerticalLayout)
        {
            return;
        }

        const auto sidebarFocus = _SidebarFocusedControl();
        if (!visible)
        {
            _ClearTabSearch();
        }
        _isVerticalRailVisible = visible;

        if (_tabView)
        {
            _tabView.Visibility(Visibility::Collapsed);
        }
        if (_tabStrip)
        {
            _tabStrip.Visibility(visible ? Visibility::Visible : Visibility::Collapsed);
        }

        _tabStrip.IsRailCollapsed(_isVerticalRailCollapsed);
        _ApplyTabListProjection();

        const bool expanded = visible && !_isVerticalRailCollapsed;
        const auto width = visible ? (_isVerticalRailCollapsed ? railCollapsedWidth : _verticalRailWidth) : 0.0;
        const auto actionMap = _settings.ActionMap();
        const auto searchChord = _GetEffectiveKeyBindingForAction(actionMap, ShortcutAction::TabSearch);
        winrt::get_self<implementation::TabStrip>(_tabStrip)->SearchKeyChordText(
            searchChord ? KeyChordSerialization::ToString(searchChord) : winrt::hstring{});
        const auto sidebarChord = _GetEffectiveKeyBindingForAction(actionMap, ShortcutAction::ToggleSidebar);
        const auto sidebarKeyChordText = sidebarChord ?
                                             KeyChordSerialization::ToString(sidebarChord) :
                                             winrt::hstring{};
        const auto tabRow = winrt::get_self<implementation::TabRowControl>(_tabRow);
        tabRow->SidebarToggleKeyChordText(sidebarKeyChordText);
        tabRow->SetVerticalRailState(visible, _isVerticalRailCollapsed, width);
        if (!expanded)
        {
            if (_newTabButton && _newTabButton.Flyout())
            {
                _newTabButton.Flyout().Hide();
            }
            _DismissTabContextMenus();
            _CancelRailSplitterDrag();

        }

        if (visible)
        {
            _SetVerticalRailColumnWidth(width);
            if (_verticalRailSplitter && expanded)
            {
                _verticalRailSplitter.IsHitTestVisible(true);
                _verticalRailSplitter.Visibility(Visibility::Visible);
            }
            else if (_verticalRailSplitter)
            {
                _verticalRailSplitter.IsHitTestVisible(false);
                _verticalRailSplitter.Visibility(Visibility::Collapsed);
            }
        }
        else
        {
            if (_verticalRailSplitter)
            {
                _verticalRailSplitter.IsHitTestVisible(false);
                _verticalRailSplitter.Visibility(Visibility::Collapsed);
            }
            _SetVerticalRailColumnWidth(0);
        }
        if (sidebarFocus && !_IsVisibleSidebarControl(sidebarFocus))
        {
            _FocusSidebarTerminalFallback();
        }
    }

    // agentrail: ⇄ titlebar button — flip the sidebar edge, persist it, and
    // reflow the rail + hosted chrome. _UpdateRailOnRightFlag raises
    // SetRailSide so the window titlebar mirrors the new side.
    void TerminalPage::ToggleRailSide()
    {
        const auto globals = _settings.GlobalSettings();
        const auto next = globals.SidebarSide() == SidebarSide::Right ? SidebarSide::Left : SidebarSide::Right;
        globals.SidebarSide(next);
        _UpdateRailOnRightFlag();
        if (_tabRow)
        {
            winrt::get_self<implementation::TabRowControl>(_tabRow)->SetRailSide(_railOnRight);
        }
        if (_isVerticalLayout)
        {
            _ApplyVerticalLayoutReshape(false);
        }
        _settings.WriteSettingsToDisk();
    }

    // agentrail: ◧ titlebar button — same path as the rail's own collapse
    // button and the settings toggle.
    void TerminalPage::ToggleRailCollapse()
    {
        _OnVerticalRailCollapseRequested(nullptr, nullptr);
    }

    // agentrail: ▭ titlebar button — three states per tab. No secondary pane
    // yet → create a default-profile terminal split off the bottom; open →
    // stash; hidden → restore.
    void TerminalPage::ToggleSecondaryTerminal()
    {
        const auto tab{ _GetFocusedTabImpl() };
        {
            std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
            log << L"SECTOGGLE-PAGE tab=" << (tab ? 1 : 0) << L"\n";
        }
        if (!tab)
        {
            return;
        }

        if (!tab->FindSecondaryPane())
        {
            auto newPane = _MakeTerminalPane();
            if (!newPane)
            {
                std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
                log << L"SECTOGGLE-PAGE makePane=null\n";
                return;
            }
            // The setting is the height in px of the bottom pane; convert to
            // the fraction of the tab that the NEW pane takes.
            const auto globals = _settings.GlobalSettings();
            const auto heightPx = static_cast<float>(globals.SecondaryTerminalHeight());
            float avail = 0.0f;
            if (const auto control = tab->GetActiveTerminalControl())
            {
                avail = static_cast<float>(control.ActualHeight());
            }
            const auto splitSize = std::clamp(heightPx / std::max(avail, 600.0f), 0.1f, 0.9f);
            {
                std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
                log << L"SECTOGGLE-PAGE splitting size=" << splitSize << L" avail=" << avail << L"\n";
            }
            tab->SplitPaneAtRoot(SplitDirection::Down, newPane, splitSize);
            tab->SetSecondaryPane(newPane);
            return;
        }

        {
            std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
            log << L"SECTOGGLE-PAGE " << (tab->IsSecondaryPaneOpen() ? L"stash" : L"restore") << L"\n";
        }
        if (tab->IsSecondaryPaneOpen())
        {
            tab->StashSecondaryPane();
        }
        else
        {
            tab->RestoreSecondaryPane();
        }
    }

    void TerminalPage::_OnVerticalRailCollapseRequested(const IInspectable&, const IInspectable&)
    {
        if (!_isVerticalLayout || !_isVerticalRailVisible)
        {
            return;
        }

        const auto collapsing = !_isVerticalRailCollapsed;
        const auto sidebarFocus = collapsing ? _SidebarFocusedControl() : nullptr;
        if (collapsing)
        {
            _ClearTabSearch();
        }
        _isVerticalRailCollapsed = collapsing;
        _SetVerticalRailVisibility(true);
        const auto globals = _settings.GlobalSettings();
        const auto previous = globals.SidebarCollapsed();
        if (previous != collapsing)
        {
            const auto hadValue = globals.HasSidebarCollapsed();
            globals.SidebarCollapsed(collapsing);
            if (!_settings.WriteSettingsToDisk())
            {
                if (hadValue)
                {
                    globals.SidebarCollapsed(previous);
                }
                else
                {
                    globals.ClearSidebarCollapsed();
                }

                auto warnings = winrt::single_threaded_vector<SettingsLoadWarnings>();
                warnings.Append(SettingsLoadWarnings::FailedToWriteToSettings);
                ShowLoadWarningsDialog.raise(*this, warnings.GetView());
            }
        }
        if (sidebarFocus && !_IsVisibleSidebarControl(sidebarFocus))
        {
            _FocusSidebarTerminalFallback();
        }
    }

    void TerminalPage::_ApplySidebarFilterSettings()
    {
        if (!_tabStrip)
        {
            return;
        }

        const auto previousApplying = std::exchange(_applyingSidebarFilters, true);
        const auto restoreApplying = wil::scope_exit([&]() noexcept { _applyingSidebarFilters = previousApplying; });
        _tabFilterMode = _tabStrip.FilterMode();
    }

    void TerminalPage::_UpdateSidebarHistoryCurrentSession()
    {
        // During selection's theme sweep, drop history refresh requests without
        // marking broad sidebar updates pending (which would force a full projection).
        // Successful selection requests the final refresh after restoring the flag.
        if (!_deferSidebarHistoryCurrentSessionRefresh && !_DeferSidebarUpdates())
        {
            _UpdateSidebarHistoryCurrentSessionCore();
        }
    }

    void TerminalPage::_UpdateSidebarHistoryCurrentSessionCore()
    {
        const auto strip = winrt::get_self<implementation::TabStrip>(_tabStrip);
        const auto manager = winrt::get_self<implementation::ContentManager>(_manager);
        strip->UpdateHistoryKeepRunning(
            [&](const winrt::hstring& paneSessionId) {
                const auto paneId = _TryParsePaneSessionId(winrt::to_string(paneSessionId));
                return paneId && manager->IsPaneKeepRunning(*paneId);
            },
            [&](const winrt::hstring& paneSessionId) {
                const auto paneId = _TryParsePaneSessionId(winrt::to_string(paneSessionId));
                return paneId && manager->KeptGroupForPane(*paneId) != winrt::guid{};
            });

        TerminalApp::TabStripHistoryItem current{ nullptr };
        MUX::Controls::TabViewItem tabItem{ nullptr };
        if (const auto tab = _GetFocusedTabImpl())
        {
            tabItem = tab->TabViewItem();
            if (const auto pane = tab->GetActivePane(); pane && pane->GetTerminalControl())
            {
                const auto paneId = pane->GetSessionId();
                for (const auto& item : _tabStrip.HistoryItems())
                {
                    if (paneId == winrt::guid{} || !item.IsLive() ||
                        _TryParsePaneSessionId(winrt::to_string(item.PaneSessionId())) != paneId)
                    {
                        continue;
                    }
                    current = item;
                    break;
                }
            }
        }
        strip->SetCurrentHistoryItem(current, tabItem);
    }

    void TerminalPage::_StartSidebarHistoryRefreshTimer()
    {
        if (!_historyRefreshTimer)
        {
            _historyRefreshTimer = Windows::UI::Xaml::DispatcherTimer{};
            _historyRefreshTimer.Interval(sidebarHistoryRefreshInterval);
            _historyRefreshTimer.Tick([weakThis{ get_weak() }](auto&&, auto&&) {
            });
        }
        _historyRefreshTimer.Start();
    }

    void TerminalPage::_StopSidebarHistoryRefreshTimer()
    {
        if (_historyRefreshTimer)
        {
            _historyRefreshTimer.Stop();
        }
        ++_historyRequestGeneration;
        _historyRefreshPending = false;
        _ResetSidebarHistoryMasterRecovery();
        if (_historyRefreshCancellation)
        {
            _historyRefreshCancellation->store(true, std::memory_order_relaxed);
        }
    }

    void TerminalPage::_ResetSidebarHistoryMasterRecovery()
    {
        if (_historyMasterRecoveryTimer)
        {
            _historyMasterRecoveryTimer.Stop();
        }
        _historyMasterUnavailableSince.reset();
    }

    bool TerminalPage::_ExpireSidebarHistoryMasterRecovery(const std::chrono::steady_clock::time_point now)
    {
        if (!_historyMasterUnavailableSince)
        {
            return false;
        }
        const auto remaining = *_historyMasterUnavailableSince + sidebarHistoryMasterRecoveryTimeout - now;
        if (remaining > std::chrono::steady_clock::duration::zero())
        {
            if (_historyMasterRecoveryTimer && _historyMasterRecoveryTimer.IsEnabled())
            {
                _historyMasterRecoveryTimer.Interval(std::chrono::ceil<Windows::Foundation::TimeSpan>(remaining));
            }
            return false;
        }
        if (_historyMasterRecoveryTimer)
        {
            if (!_historyMasterRecoveryTimer.IsEnabled())
            {
                return true;
            }
            _historyMasterRecoveryTimer.Stop();
        }
        // Expire the UI without releasing ownership of a capture that is still running.
        winrt::get_self<implementation::TabStrip>(_tabStrip)->HistoryRefreshError(RS_(L"VerticalTabsHistoryLoadError"));
        _tabStrip.HistoryLoading(false);
        if (_historyRefreshTimer)
        {
            _historyRefreshTimer.Interval(sidebarHistoryRefreshInterval);
        }
        return true;
    }

    void TerminalPage::_CloseSidebarHistory(const bool restoreFocus)
    {
        if (!_tabStrip || !_tabStrip.HistoryActive())
        {
            return;
        }

        _tabStrip.HistoryActive(false);
        if (restoreFocus && _tabSearchQuery.empty())
        {
            _FocusSidebarTerminalFallback();
        }
    }

    void TerminalPage::_RequestSidebarHistoryRefresh(const bool initialLoad)
    {
        if (_tabStrip.HistoryActivating())
        {
            _historyRefreshPending = true;
            return;
        }
        if (initialLoad)
        {
            _ResetSidebarHistoryMasterRecovery();
            _historyRetryDelay = std::chrono::seconds{ 0 };
            _historyNextRefresh = {};
            _tabStrip.HistoryError(L"");
            winrt::get_self<implementation::TabStrip>(_tabStrip)->HistoryRefreshError(L"");
            _tabStrip.HistoryLoading(true);
        }
        else
        {
            _ExpireSidebarHistoryMasterRecovery(std::chrono::steady_clock::now());
        }
        if (_historyRefreshInFlight)
        {
            _historyRefreshPending = true;
            return;
        }
        if (std::chrono::steady_clock::now() < _historyNextRefresh)
        {
            return;
        }

        _historyRefreshInFlight = true;
        _historyRefreshPending = false;
        ++_historyRequestGeneration;
        _historyRefreshCancellation = std::make_shared<std::atomic<bool>>(false);
    }

    winrt::hstring TerminalPage::_SidebarHistoryStatusText(const std::string_view status)
    {
        if (status == "Complete")
        {
            return RS_(L"VerticalTabsHistoryStatusComplete");
        }
        if (status == "Idle")
        {
            return RS_(L"VerticalTabsHistoryStatusIdle");
        }
        if (status == "InUse")
        {
            return RS_(L"VerticalTabsHistoryStatusInUse");
        }
        if (status == "Working")
        {
            return RS_(L"VerticalTabsHistoryStatusWorking");
        }
        if (status == "Attention")
        {
            return RS_(L"VerticalTabsHistoryStatusAttention");
        }
        if (status == "Error")
        {
            return RS_(L"VerticalTabsHistoryStatusError");
        }
        if (status == "Ended" || status == "Historical")
        {
            return RS_(L"VerticalTabsHistoryStatusHistorical");
        }
        return RS_(L"VerticalTabsHistoryStatusUnknown");
    }

    static winrt::hstring _SidebarHistoryLanguageTag()
    {
        try
        {
            const auto context = winrt::Windows::ApplicationModel::Resources::Core::ResourceContext::GetForViewIndependentUse();
            const auto languages = context.Languages();
            if (languages.Size() > 0)
            {
                return languages.GetAt(0);
            }
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION();
        }

        return {};
    }

    winrt::hstring TerminalPage::_FormatLocalizedPercentValue(const uint32_t progressValue,
                                                              const std::wstring_view languageTag)
    {
        try
        {
            using namespace winrt::Windows::Globalization::NumberFormatting;

            const auto effectiveLanguage = languageTag.empty() ? _SidebarHistoryLanguageTag() :
                                                                 winrt::hstring{ languageTag };
            const auto formatter = effectiveLanguage.empty() ?
                                       PercentFormatter{} :
                                       PercentFormatter(winrt::single_threaded_vector<winrt::hstring>({ effectiveLanguage }), L"ZZ");
            return formatter.FormatDouble(static_cast<double>(progressValue) / 100.0);
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION();
        }

        return winrt::hstring{ fmt::format(FMT_COMPILE(L"{}%"), progressValue) };
    }

    winrt::hstring TerminalPage::_SidebarHistoryAgeText(const std::optional<uint64_t> lastActivityAtMs, const uint64_t nowMs, const std::wstring_view languageTag)
    {
        if (!lastActivityAtMs || *lastActivityAtMs == 0)
        {
            return RS_(L"VerticalTabsHistoryAgeUnknown");
        }

        constexpr auto endOfSupportedDates = std::chrono::sys_days{ std::chrono::year{ 9999 } / 12 / 31 } + std::chrono::days{ 1 };
        constexpr auto endOfSupportedMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(endOfSupportedDates.time_since_epoch()).count());
        if (*lastActivityAtMs >= endOfSupportedMs || nowMs >= endOfSupportedMs)
        {
            LOG_HR(E_INVALIDARG);
            return RS_(L"VerticalTabsHistoryAgeUnknown");
        }

        // A future timestamp can result from clock skew; never let it underflow.
        const auto seconds = nowMs > *lastActivityAtMs ? (nowMs - *lastActivityAtMs) / 1000 : 0;
        if (seconds < 60)
        {
            return RS_(L"VerticalTabsHistoryAgeJustNow");
        }
        try
        {
            const auto effectiveLanguage = languageTag.empty() ? _SidebarHistoryLanguageTag() : winrt::hstring{ languageTag };
            auto unit = UDAT_REL_UNIT_MINUTE;
            auto count = static_cast<double>(seconds / 60);
            if (seconds >= 3600)
            {
                unit = UDAT_REL_UNIT_HOUR;
                count = static_cast<double>(seconds / 3600);
            }
            if (seconds >= 86400)
            {
                unit = UDAT_REL_UNIT_DAY;
                count = static_cast<double>(seconds / 86400);
            }
            UErrorCode status = U_ZERO_ERROR;
            const auto tag = winrt::to_string(effectiveLanguage);
            std::string locale(ULOC_FULLNAME_CAPACITY, '\0');
            if (!tag.empty())
            {
                int32_t parsedLength = 0;
                auto length = uloc_forLanguageTag(tag.c_str(), locale.data(), static_cast<int32_t>(locale.size()), &parsedLength, &status);
                if (status == U_BUFFER_OVERFLOW_ERROR)
                {
                    status = U_ZERO_ERROR;
                    locale.resize(static_cast<size_t>(length) + 1);
                    length = uloc_forLanguageTag(tag.c_str(), locale.data(), static_cast<int32_t>(locale.size()), &parsedLength, &status);
                }
                THROW_HR_IF_MSG(E_INVALIDARG, U_FAILURE(status) || parsedLength != static_cast<int32_t>(tag.size()), "Invalid ICU language tag: %hs", u_errorName(status));
                locale.resize(length);
            }
            if (seconds >= 7 * 86400)
            {
                using DateFormatter = wistd::unique_ptr<UDateFormat, wil::function_deleter<decltype(&udat_close), &udat_close>>;
                const UChar utc[]{ u'U', u'T', u'C' };
                DateFormatter formatter{ udat_open(UDAT_NONE, UDAT_LONG, tag.empty() ? nullptr : locale.c_str(), utc, ARRAYSIZE(utc), nullptr, 0, &status) };
                THROW_HR_IF_MSG(E_FAIL, U_FAILURE(status) != 0, "ICU calendar date formatter: %hs", u_errorName(status));
                std::vector<UChar> buffer(128);
                auto length = udat_format(formatter.get(), static_cast<UDate>(*lastActivityAtMs), buffer.data(), static_cast<int32_t>(buffer.size()), nullptr, &status);
                if (status == U_BUFFER_OVERFLOW_ERROR)
                {
                    status = U_ZERO_ERROR;
                    buffer.resize(static_cast<size_t>(length) + 1);
                    length = udat_format(formatter.get(), static_cast<UDate>(*lastActivityAtMs), buffer.data(), static_cast<int32_t>(buffer.size()), nullptr, &status);
                }
                THROW_HR_IF_MSG(E_FAIL, U_FAILURE(status) != 0, "ICU calendar date: %hs", u_errorName(status));
                return winrt::hstring{ std::wstring{ buffer.data(), buffer.data() + length } };
            }

            using Formatter = wistd::unique_ptr<URelativeDateTimeFormatter, wil::function_deleter<decltype(&ureldatefmt_close), &ureldatefmt_close>>;
            Formatter formatter{ ureldatefmt_open(tag.empty() ? nullptr : locale.c_str(), nullptr, UDAT_STYLE_LONG, UDISPCTX_CAPITALIZATION_NONE, &status) };
            THROW_HR_IF_MSG(E_FAIL, U_FAILURE(status) != 0, "ICU relative formatter: %hs", u_errorName(status));
            std::vector<UChar> buffer(128);
            auto length = ureldatefmt_formatNumeric(formatter.get(), -count, unit, buffer.data(), static_cast<int32_t>(buffer.size()), &status);
            if (status == U_BUFFER_OVERFLOW_ERROR)
            {
                status = U_ZERO_ERROR;
                buffer.resize(static_cast<size_t>(length) + 1);
                length = ureldatefmt_formatNumeric(formatter.get(), -count, unit, buffer.data(), static_cast<int32_t>(buffer.size()), &status);
            }
            THROW_HR_IF_MSG(E_FAIL, U_FAILURE(status) != 0, "ICU relative time: %hs", u_errorName(status));
            return winrt::hstring{ std::wstring{ buffer.data(), buffer.data() + length } };
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION();
        }
        return RS_(L"VerticalTabsHistoryAgeUnknown");
    }

    TerminalPage::_SidebarHistorySnapshot TerminalPage::_ParseSidebarHistorySnapshot(const std::string& output, const uint64_t currentWindowId)
    {
        _SidebarHistorySnapshot snapshot;
        snapshot.state = _SidebarHistorySnapshot::State::InvalidResponse;
        Json::Value response;
        Json::CharReaderBuilder builder;
        builder["failIfExtra"] = true;
        std::istringstream json{ output };
        std::string errors;
        if (!Json::parseFromStream(builder, json, &response, &errors) ||
            !response.isObject() || !response["sessions"].isArray() ||
            !response["history_status"].isString() ||
            (!response["history_error_kind"].isNull() && !response["history_error_kind"].isString()))
        {
            return snapshot;
        }
        const auto historyStatus = response["history_status"].asString();
        if (historyStatus == "loading")
        {
            snapshot.state = _SidebarHistorySnapshot::State::Loading;
        }
        else if (historyStatus == "ready")
        {
            snapshot.state = _SidebarHistorySnapshot::State::Ready;
        }
        else if (historyStatus == "error")
        {
            snapshot.state = response["history_error_kind"].asString() == "timeout" ?
                                 _SidebarHistorySnapshot::State::Timeout :
                                 _SidebarHistorySnapshot::State::Error;
        }
        else
        {
            return snapshot;
        }

        const auto nowMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                     std::chrono::system_clock::now().time_since_epoch())
                                                     .count());
        for (const auto& row : response["sessions"])
        {
            const auto stringFields = { "session_id", "provider_id", "title", "cwd", "pane_session_id", "session_universe", "status", "origin" };
            if (!row.isObject() ||
                std::ranges::any_of(stringFields, [&](const auto key) {
                    return !row[key].isNull() && !row[key].isString();
                }))
            {
                snapshot.state = _SidebarHistorySnapshot::State::InvalidResponse;
                snapshot.items.clear();
                return snapshot;
            }

            const auto& cliSource = row["cli_source"];
            const auto& location = row["location"];
            const auto validCliSource = cliSource.isNull() || cliSource.isString() ||
                                        (cliSource.isObject() && cliSource.size() == 1 && cliSource["Unknown"].isString());
            const auto validLocation = location.isNull() ||
                                       (location.isString() && (location.asString() == "Host" || location.asString() == "Unknown")) ||
                                       (location.isObject() && location.size() == 1 &&
                                        location["Wsl"].isObject() && location["Wsl"]["distro"].isString());
            if (!validCliSource || !validLocation)
            {
                snapshot.state = _SidebarHistorySnapshot::State::InvalidResponse;
                snapshot.items.clear();
                return snapshot;
            }

            const auto sessionId = row.get("session_id", "").asString();
            auto providerId = row.get("provider_id", "").asString();
            if (providerId.empty() && row["cli_source"].isString())
            {
                providerId = row["cli_source"].asString();
                std::ranges::transform(providerId, providerId.begin(), [](const unsigned char ch) {
                    return static_cast<char>(std::tolower(ch));
                });
            }
            if (sessionId.empty() || providerId.empty())
            {
                continue;
            }
            std::string wslDistro;
            if (location.isString() && location.asString() == "Host")
            {
            }
            else if (location.isObject() &&
                     location["Wsl"].isObject() &&
                     location["Wsl"]["distro"].isString())
            {
                wslDistro = location["Wsl"]["distro"].asString();
                if (wslDistro.empty())
                {
                    continue;
                }
            }
            else
            {
                continue;
            }

            const auto status = row["status"].isString() ? row["status"].asString() : std::string{};
            const auto isLive = status == "Idle" ||
                                status == "Working" ||
                                status == "Attention" ||
                                status == "Error";
            const auto isHistorical = status == "Ended" ||
                                      status == "Historical";
            const auto origin = row["origin"].isString() ? row["origin"].asString() : std::string{};

            auto title = row.get("title", "").asString();
            if (const auto lineBreak = title.find_first_of("\r\n"); lineBreak != std::string::npos)
            {
                title.resize(lineBreak);
            }
            const auto cwd = row.get("cwd", "").asString();
            if (title.empty() && !cwd.empty())
            {
                title = winrt::to_string(winrt::hstring{
                    std::filesystem::path{ winrt::to_hstring(cwd).c_str() }.filename().native() });
            }
            if (title.empty())
            {
                title = providerId + " session " + sessionId.substr(0, (std::min)(sessionId.size(), size_t{ 8 }));
            }

            auto item = winrt::make<TerminalApp::implementation::TabStripHistoryItem>();
            item.SessionId(winrt::to_hstring(sessionId));
            item.Title(winrt::to_hstring(title));
            const auto& lastActivity = row["last_activity_at_ms"];
            const auto lastActivityAtMs = lastActivity.isUInt64() ? std::optional<uint64_t>{ lastActivity.asUInt64() } : std::nullopt;
            item.Subtitle(_SidebarHistoryAgeText(lastActivityAtMs, nowMs));
            auto statusText = _SidebarHistoryStatusText(status);
            const auto& ownerWindow = row["owner_window_id"];
            const auto& backgroundTab = row["background_tab"];
            const auto background = isLive && backgroundTab.isBool() && backgroundTab.asBool();
            const auto otherWindow = isLive && backgroundTab.isBool() && !backgroundTab.asBool() &&
                currentWindowId != 0 && ownerWindow.isUInt64() &&
                ownerWindow.asUInt64() != 0 && ownerWindow.asUInt64() != currentWindowId;
            item.Cwd(winrt::to_hstring(cwd));
            item.PaneSessionId(winrt::to_hstring(row.get("pane_session_id", "").asString()));
            item.AgentId(winrt::to_hstring(providerId));
            const auto locationTag = location.isString() ? std::string{ "host" } : std::string{ "wsl" };
            item.AgentSource(winrt::to_hstring(locationTag));
            item.WslDistro(winrt::to_hstring(wslDistro));
            item.SessionUniverse(winrt::to_hstring(row.get("session_universe", "").asString()));
            item.Status(winrt::to_hstring(status));
            item.IsLive(isLive || status == "InUse");
            item.IsHistorical(isHistorical);
            const auto nativeItem = winrt::get_self<TerminalApp::implementation::TabStripHistoryItem>(item);
            nativeItem->LastActivityAtMs(lastActivityAtMs);
            nativeItem->BackgroundTab(background);
            nativeItem->OtherWindow(otherWindow);
            if constexpr (Feature_ProgramStatusProtocol::IsEnabled())
            {
                const auto& pane = row["pane_status"];
                if (isLive && pane.isObject() && pane["provider_id"] == providerId &&
                    pane["location"] == location &&
                    pane["session_universe"] == row["session_universe"] &&
                    pane["pane_id"].isString() &&
                    _TryParsePaneSessionId(pane["pane_id"].asString()) == _TryParsePaneSessionId(row.get("pane_session_id", "").asString()) &&
                    _TryParsePaneSessionId(pane["pane_id"].asString()).has_value())
                {
                    nativeItem->ProgramStatus(_ParseHistoryProgramStatus(pane));
                }
            }
            nativeItem->UpdateStatusText(statusText);
            snapshot.items.emplace_back(std::move(item));
        }
        return snapshot;
    }

    std::wstring TerminalPage::_BuildSessionsListArguments(const std::wstring_view masterPipe)
    {
        std::wstring arguments{ L"sessions list --json --include-status" };
        arguments.append(L" --master \"");
        arguments.append(masterPipe);
        arguments.push_back(L'"');
        return arguments;
    }

    TerminalPage::_SidebarHistorySnapshot TerminalPage::_ParseSidebarHistoryFailure(const std::string& output)
    {
        _SidebarHistorySnapshot snapshot;
        Json::Value response;
        Json::CharReaderBuilder builder;
        builder["failIfExtra"] = true;
        std::istringstream json{ output };
        std::string errors;
        if (Json::parseFromStream(builder, json, &response, &errors) &&
            response.isObject() && response["error"].isObject() &&
            response["error"]["kind"].isString() &&
            response["error"]["kind"].asString() == "master_unavailable")
        {
            snapshot.state = _SidebarHistorySnapshot::State::MasterUnavailable;
        }
        return snapshot;
    }

    void TerminalPage::_CompleteSidebarHistoryRefresh(const uint64_t generation, _SidebarHistorySnapshot snapshot)
    {
        _historyRefreshInFlight = false;
        _historyRefreshCancellation.reset();
        if (_historyRequestGeneration != generation || _tabStrip.HistoryActivating())
        {
            if (_historyRefreshPending && !_tabStrip.HistoryActivating())
            {
                _historyRefreshPending = false;
                _RequestSidebarHistoryRefresh(_tabStrip.HistoryLoading());
            }
            return;
        }

        using State = _SidebarHistorySnapshot::State;
        const auto strip = winrt::get_self<implementation::TabStrip>(_tabStrip);
        if (snapshot.state != State::Ready)
        {
            strip->InvalidateHistorySnapshotReadiness();
        }
        if (snapshot.state == State::Cancelled)
        {
            _ResetSidebarHistoryMasterRecovery();
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (snapshot.state == State::MasterUnavailable)
        {
            if (!_historyMasterUnavailableSince)
            {
                _historyMasterUnavailableSince = now;
                if (!_historyMasterRecoveryTimer)
                {
                    _historyMasterRecoveryTimer = Windows::UI::Xaml::DispatcherTimer{};
                    _historyMasterRecoveryTimer.Tick([weakThis{ get_weak() }](auto&&, auto&&) {
                        if (const auto page = weakThis.get())
                        {
                            page->_ExpireSidebarHistoryMasterRecovery(std::chrono::steady_clock::now());
                        }
                    });
                }
                _historyMasterRecoveryTimer.Interval(std::chrono::ceil<Windows::Foundation::TimeSpan>(
                    *_historyMasterUnavailableSince + sidebarHistoryMasterRecoveryTimeout - std::chrono::steady_clock::now()));
                _historyMasterRecoveryTimer.Start();
            }
            if (now - *_historyMasterUnavailableSince >= sidebarHistoryMasterRecoveryTimeout)
            {
                _historyMasterRecoveryTimer.Stop();
                snapshot.state = State::Error;
            }
        }
        else
        {
            _ResetSidebarHistoryMasterRecovery();
        }
        if (_historyRefreshTimer)
        {
            _historyRefreshTimer.Interval(snapshot.state == State::MasterUnavailable || snapshot.state == State::Loading ?
                                              sidebarHistoryFastRefreshInterval :
                                              sidebarHistoryRefreshInterval);
        }
        if (snapshot.state == State::Timeout)
        {
        }
        if (snapshot.state == State::Ready ||
            (snapshot.state != State::InvalidResponse && !snapshot.items.empty()))
        {
            for (const auto& item : snapshot.items)
            {
                winrt::get_self<TabStripHistoryItem>(item)->SyncIcon(_ResolveSidebarHistoryIconPath(item));
            }
            strip->CommitHistorySnapshot(std::move(snapshot.items), snapshot.state == State::Ready);
        }
        if (snapshot.state == State::Error)
        {
            strip->HistoryRefreshError(RS_(L"VerticalTabsHistoryLoadError"));
        }
        else if (snapshot.state == State::InvalidResponse)
        {
            strip->HistoryRefreshError(RS_(L"VerticalTabsHistoryInvalidResponse"));
        }
        else
        {
            strip->HistoryRefreshError(L"");
        }
        if (snapshot.state == State::MasterUnavailable)
        {
            _historyRetryDelay = sidebarHistoryFastRefreshInterval;
            _historyNextRefresh = now + _historyRetryDelay;
            _historyRefreshPending = false;
        }
        else if (snapshot.state == State::Error || snapshot.state == State::InvalidResponse || snapshot.state == State::Timeout)
        {
            _historyRetryDelay = (std::min)((std::max)(_historyRetryDelay * 2, std::chrono::seconds{ 5 }), std::chrono::seconds{ 60 });
            _historyNextRefresh = std::chrono::steady_clock::now() + _historyRetryDelay;
            _historyRefreshPending = false;
        }
        else if (snapshot.state == State::Ready || snapshot.state == State::Loading)
        {
            _historyRetryDelay = std::chrono::seconds{ 0 };
            _historyNextRefresh = {};
        }
        _tabStrip.HistoryLoading(snapshot.state == State::Loading || snapshot.state == State::Timeout || snapshot.state == State::MasterUnavailable);
        if (_historyRefreshPending)
        {
            _historyRefreshPending = false;
            _RequestSidebarHistoryRefresh(false);
        }
    }

    TerminalPage::_SidebarHistoryActivationRequest TerminalPage::_PrepareSidebarHistoryActivation(TerminalApp::TabStripHistoryItem const& item, const std::wstring_view masterPipe)
    {
        const auto windowId = _WindowProperties.WindowId();
        const auto quote = [](std::wstring_view value) {
            std::wstring quoted{ L"\"" };
            size_t slashes = 0;
            for (const auto ch : value)
            {
                if (ch == L'\\')
                {
                    ++slashes;
                    continue;
                }
                if (ch == L'"')
                {
                    quoted.append(slashes * 2 + 1, L'\\');
                    quoted.push_back(L'"');
                    slashes = 0;
                    continue;
                }
                quoted.append(slashes, L'\\');
                slashes = 0;
                quoted.push_back(ch);
            }
            quoted.append(slashes * 2, L'\\');
            quoted.push_back(L'"');
            return quoted;
        };

        std::wstring args{
            L"sessions activate --json --master " + quote(masterPipe) +
            L" --session-id " + quote(item.SessionId()) +
            L" --provider " + quote(item.AgentId()) +
            L" --location " + quote(item.AgentSource()) +
            L" --window-id " + std::to_wstring(windowId)
        };
        if (!item.SessionUniverse().empty())
        {
            args.append(L" --universe ").append(quote(item.SessionUniverse()));
        }

        if (const auto pending = _historyUnresolvedActivations.find(args); pending != _historyUnresolvedActivations.end())
        {
            const auto age = _historyActivationAges.find(pending->second);
            return { std::move(args), pending->second, true, age == _historyActivationAges.end() ? -1 : age->second };
        }
        winrt::guid activationGuid{};
        THROW_IF_FAILED(CoCreateGuid(reinterpret_cast<GUID*>(&activationGuid)));
        const auto activationId = winrt::to_hstring(activationGuid);
        _historyUnresolvedActivations.emplace(args, activationId);
        const auto nowMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                     std::chrono::system_clock::now().time_since_epoch())
                                                     .count());
        const auto ageDays = ::TerminalApp::SidebarTelemetry::AgeDays(
            winrt::get_self<TabStripHistoryItem>(item)->LastActivityAtMs(), nowMs);
        if (_historyActivationAges.size() >= 512)
        {
            _historyActivationAges.clear();
        }
        _historyActivationAges.emplace(activationId, ageDays);
        return { std::move(args), activationId, false, ageDays };
    }

    TerminalPage::_SidebarHistoryActivationResult TerminalPage::_ParseSidebarHistoryActivation(const std::string& output, const winrt::hstring& activationId)
    {
        Json::Value response;
        Json::CharReaderBuilder builder;
        std::istringstream json{ output };
        std::string errors;
        if (!Json::parseFromStream(builder, json, &response, &errors) || !response.isObject() ||
            !response["activation_id"].isString() || response["activation_id"].asString() != winrt::to_string(activationId) ||
            !response["accepted"].isBool() || !response["action"].isString() ||
            (response.isMember("launched") && !response["launched"].isBool()) ||
            (response.isMember("state") && !response["state"].isString()) ||
            (!response["detail"].isNull() && !response["detail"].isString()))
        {
            return {};
        }

        using State = _SidebarHistoryActivationResult::State;
        const auto state = response.get("state", "complete").asString();
        if (state == "complete")
        {
            const auto accepted = response["accepted"].asBool();
            const auto action = response["action"].asString();
            const auto launched = response.get("launched", accepted && action == "resume_cli").asBool();
            return { State::Complete, accepted, winrt::to_hstring(response.get("detail", "").asString()), action, launched };
        }
        if (state == "pending" && !response["accepted"].asBool())
        {
            return { State::Pending, false, {} };
        }
        if (state == "unknown" && !response["accepted"].asBool())
        {
            return { State::Unknown, false, winrt::to_hstring(response.get("detail", "").asString()) };
        }
        return {};
    }

    void TerminalPage::_ReconcileSidebarHistoryActivation(const _SidebarHistoryActivationRequest& request, const _SidebarHistoryActivationResult& result)
    {
        if (result.state == _SidebarHistoryActivationResult::State::Complete)
        {
            const auto pending = _historyUnresolvedActivations.find(request.arguments);
            if (pending != _historyUnresolvedActivations.end() && pending->second == request.id)
            {
                _historyUnresolvedActivations.erase(pending);
                if (result.launched && result.action == "resume_cli")
                {
                    _LogSidebarSessionResumed(request.ageDays, "cli", "launched");
                }
            }
        }
    }

    void TerminalPage::_LogSidebarSessionResumed(const int64_t ageDays, const char* route, const char* outcome) const
    {
        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "SidebarSessionResumed",
            TraceLoggingInt64(ageDays, "age_days"),
            TraceLoggingString(route, "Route"),
            TraceLoggingString(outcome, "Outcome"),
            TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
            TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
    }

    safe_void_coroutine TerminalPage::_ActivateSidebarHistoryItem(TerminalApp::TabStripHistoryItem item)
    {
        if (!item || _tabStrip.HistoryActivating())
        {
            co_return;
        }

        const auto weakThis = get_weak();
        const auto dispatcher = Dispatcher();
        const auto request = _PrepareSidebarHistoryActivation(item, SharedWta::Instance().MasterPipeName());
        auto args = request.arguments;
        args.append(L" --activation-id \"").append(request.id.c_str()).append(L"\"");
        if (request.statusOnly)
        {
            args.append(L" --status-only");
        }
        const auto activationSerial = ++_historyActivationSerial;
        _StopSidebarHistoryRefreshTimer();
        _tabStrip.HistoryActivating(true);
        _tabStrip.HistoryError(L"");

        co_await winrt::resume_background();
        namespace Wta = ::Microsoft::Terminal::WtaProcess;
        const auto wtaPath = Wta::ResolveWtaExePath();
        const auto capture = [&](const DWORD timeout) {
            const auto result = Wta::RunWtaCapture(wtaPath, args, timeout, nullptr, false);
            if (result.completed && result.exitCode == 0)
            {
                return _ParseSidebarHistoryActivation(result.output, request.id);
            }
            return _SidebarHistoryActivationResult{};
        };
        auto result = capture(request.statusOnly ? 5'000 : 15'000);
        if (!request.statusOnly && result.state != _SidebarHistoryActivationResult::State::Complete)
        {
            // A timeout may follow a successful mutation. Never redispatch it.
            args.append(L" --status-only");
            result = capture(5'000);
        }

        co_await wil::resume_foreground(dispatcher);
        if (const auto page = weakThis.get())
        {
            // Closing/reopening invalidates the UI callback, not the operation ID.
            page->_ReconcileSidebarHistoryActivation(request, result);
            if (page->_CompleteSidebarHistoryActivation(activationSerial, result.accepted, result.detail))
            {
                page->_StartSidebarHistoryRefreshTimer();
                page->_RequestSidebarHistoryRefresh(false);
            }
        }
    }

    bool TerminalPage::_CompleteSidebarHistoryActivation(const uint64_t activationSerial, const bool accepted, const winrt::hstring& detail)
    {
        (void)detail;
        if (!accepted)
        {
        }
        if (_historyActivationSerial != activationSerial)
        {
            return false;
        }
        _tabStrip.HistoryActivating(false);
        _tabStrip.HistoryError(L"");
        return true;
    }

    void TerminalPage::_ClearTabSearch()
    {
        if (!_tabSearchActive && _tabSearchQuery.empty())
        {
            return;
        }

        if (_tabStrip)
        {
            _tabStrip.SearchActive(false);
            _tabStrip.SearchQuery(L"");
        }
        _tabSearchActive = false;
        _tabSearchQuery.clear();
    }

    void TerminalPage::_CancelRailSplitterDrag()
    {
        const auto pointer = std::exchange(_railSplitterPointer, nullptr);
        if (pointer && _verticalRailSplitter)
        {
            _verticalRailSplitter.ReleasePointerCapture(pointer);
        }
        _RestoreRailSplitterCursor();
    }

    void TerminalPage::_SetRailSplitterCursor()
    {
        const auto cw = CoreWindow::GetForCurrentThread();
        if (!cw)
        {
            return;
        }
        if (!_railSplitterCursorSaved)
        {
            _railSplitterPriorCursor = cw.PointerCursor();
            _railSplitterCursorSaved = true;
        }
        cw.PointerCursor(CoreCursor{ CoreCursorType::SizeWestEast, 0 });
    }

    void TerminalPage::_RestoreRailSplitterCursor()
    {
        if (!_railSplitterCursorSaved)
        {
            return;
        }
        if (const auto cw = CoreWindow::GetForCurrentThread())
        {
            cw.PointerCursor(_railSplitterPriorCursor);
        }
        _railSplitterPriorCursor = nullptr;
        _railSplitterCursorSaved = false;
    }

    void TerminalPage::_OnRailSplitterPointerEntered(const IInspectable&, const WUX::Input::PointerRoutedEventArgs&)
    {
        _SetRailSplitterCursor();
    }

    void TerminalPage::_OnRailSplitterPointerExited(const IInspectable&, const WUX::Input::PointerRoutedEventArgs&)
    {
        if (!_railSplitterPointer)
        {
            _RestoreRailSplitterCursor();
        }
    }

    void TerminalPage::_OnRailSplitterPointerPressed(const IInspectable&, const WUX::Input::PointerRoutedEventArgs& e)
    {
        if (!_verticalRailSplitter ||
            _verticalRailSplitter.Visibility() != Visibility::Visible ||
            !_verticalRailSplitter.IsHitTestVisible() ||
            _railSplitterPointer)
        {
            return;
        }
        const auto point = e.GetCurrentPoint(Root());
        if (point.Properties().IsRightButtonPressed() || point.Properties().IsMiddleButtonPressed())
        {
            return;
        }
        const auto pointer = e.Pointer();
        if (!_verticalRailSplitter.CapturePointer(pointer))
        {
            return;
        }
        _railSplitterPointer = pointer;
        _railSplitterStartWidth = _verticalRailWidth;
        _railSplitterStartPointer = point.Position();
        _SetRailSplitterCursor();
        e.Handled(true);
    }

    void TerminalPage::_OnRailSplitterPointerMoved(const IInspectable&, const WUX::Input::PointerRoutedEventArgs& e)
    {
        const auto pointer = e.Pointer();
        if (!_railSplitterPointer ||
            !pointer ||
            pointer.PointerId() != _railSplitterPointer.PointerId() ||
            !_verticalRailSplitter ||
            _verticalRailSplitter.Visibility() != Visibility::Visible)
        {
            return;
        }
        const auto point = e.GetCurrentPoint(Root()).Position();
        auto delta = static_cast<double>(point.X - _railSplitterStartPointer.X);
        if (_railOnRight)
        {
            delta = -delta;
        }
        const auto requested = std::clamp(_railSplitterStartWidth + delta, railMin, railMax);
        if (std::isfinite(requested))
        {
            _verticalRailWidth = requested;
            _SetVerticalRailColumnWidth(_verticalRailWidth);
            winrt::get_self<implementation::TabRowControl>(_tabRow)->SetVerticalRailState(true, false, _verticalRailWidth);
        }
        e.Handled(true);
    }

    void TerminalPage::_OnRailSplitterPointerReleased(const IInspectable&, const WUX::Input::PointerRoutedEventArgs& e)
    {
        const auto pointer = e.Pointer();
        if (!_railSplitterPointer ||
            !pointer ||
            pointer.PointerId() != _railSplitterPointer.PointerId() ||
            !_verticalRailSplitter ||
            _verticalRailSplitter.Visibility() != Visibility::Visible ||
            !std::isfinite(_verticalRailWidth))
        {
            return;
        }

        const auto finalWidth = std::clamp(_verticalRailWidth, railMin, railMax);
        const auto capturedPointer = std::exchange(_railSplitterPointer, nullptr);
        _verticalRailSplitter.ReleasePointerCapture(capturedPointer);
        _RestoreRailSplitterCursor();

        const auto persistedWidth = static_cast<int32_t>(std::lround(finalWidth));
        if (persistedWidth != _settings.GlobalSettings().TabLayoutVerticalWidth())
        {
            _settings.GlobalSettings().TabLayoutVerticalWidth(persistedWidth);
            _settings.WriteSettingsToDisk();
        }
        e.Handled(true);
    }

    void TerminalPage::_OnRailSplitterPointerCaptureLost(const IInspectable&, const WUX::Input::PointerRoutedEventArgs& e)
    {
        const auto pointer = e.Pointer();
        if (_railSplitterPointer &&
            pointer &&
            pointer.PointerId() != _railSplitterPointer.PointerId())
        {
            return;
        }
        _railSplitterPointer = nullptr;
        _RestoreRailSplitterCursor();
    }

    // Method Description:
    // - Process all the startup actions in the provided list of startup
    //   actions. We'll do this all at once here.
    // Arguments:
    // - actions: a winrt vector of actions to process. Note that this must NOT
    //   be an IVector&, because we need the collection to be accessible on the
    //   other side of the co_await.
    // - initial: if true, we're parsing these args during startup, and we
    //   should fire an Initialized event.
    // - cwd: If not empty, we should try switching to this provided directory
    //   while processing these actions. This will allow something like `wt -w 0
    //   nt -d .` from inside another directory to work as expected.
    // Return Value:
    // - <none>
    safe_void_coroutine TerminalPage::ProcessStartupActions(std::vector<ActionAndArgs> actions,
                                                            const winrt::hstring cwd,
                                                            const winrt::hstring env,
                                                            const bool forceFirstActionSynchronous)
    {
        const auto strong = get_strong();

        // If the caller provided a CWD, "switch" to that directory, then switch
        // back once we're done.
        auto originalVirtualCwd{ _WindowProperties.VirtualWorkingDirectory() };
        auto originalVirtualEnv{ _WindowProperties.VirtualEnvVars() };
        auto restoreCwd = wil::scope_exit([&]() {
            if (!cwd.empty())
            {
                // ignore errors, we'll just power on through. We'd rather do
                // something rather than fail silently if the directory doesn't
                // actually exist.
                _WindowProperties.VirtualWorkingDirectory(originalVirtualCwd);
                _WindowProperties.VirtualEnvVars(originalVirtualEnv);
            }
        });
        if (!cwd.empty())
        {
            _WindowProperties.VirtualWorkingDirectory(cwd);
            _WindowProperties.VirtualEnvVars(env);
        }

        // The current TerminalWindow & TerminalPage architecture is rather instable
        // and fails to start up if the first tab isn't created synchronously.
        //
        // While that's a fair assumption in on itself, simultaneously WinUI will
        // not assign tab contents a size if they're not shown at least once,
        // which we need however in order to initialize ControlCore with a size.
        //
        // So, we do two things here:
        // * DO NOT suspend if this is the first tab.
        // * DO suspend between the creation of panes (or tabs) in order to allow
        //   WinUI to layout the new controls and for ControlCore to get a size.
        //
        // This same logic is also applied to CreateTabFromConnection.
        //
        // See GH#13136.
        auto suspend = _tabs.Size() > 0 && !forceFirstActionSynchronous;

        ++_startupActionReplayDepth;
        auto clearReplaying = wil::scope_exit([this]() noexcept {
            if (_startupActionReplayDepth > 0)
            {
                --_startupActionReplayDepth;
            }
            if (_startupActionReplayDepth == 0)
            {
                _ScheduleStartupStructureSettled();
            }
        });

        for (size_t i = 0; i < actions.size(); ++i)
        {
            if (suspend)
            {
                co_await wil::resume_foreground(Dispatcher(), CoreDispatcherPriority::Low);
            }

            _actionDispatch->DoAction(actions[i]);
            suspend = true;
        }

        clearReplaying.reset();

        // GH#6586: now that we're done processing all startup commands,
        // focus the active control. This will work as expected for both
        // commandline invocations and for `wt` action invocations.
        if (const auto& tabImpl{ _GetFocusedTabImpl() })
        {
            if (const auto& content{ tabImpl->GetActiveContent() })
            {
                content.Focus(FocusState::Programmatic);
            }
        }
    }

    void TerminalPage::_ScheduleStartupStructureSettled() noexcept
    {
        if (_startupStructureSettleQueued)
        {
            return;
        }

        try
        {
            const auto dispatcher = winrt::Windows::System::DispatcherQueue::GetForCurrentThread();
            if (!dispatcher)
            {
                return;
            }

            _startupStructureSettleQueued = true;
            const auto queued = dispatcher.TryEnqueue(
                winrt::Windows::System::DispatcherQueuePriority::Low,
                [weakSelf = get_weak()]() {
                    if (const auto self{ weakSelf.get() })
                    {
                        self->_startupStructureSettleQueued = false;
                        self->_OnStartupStructureSettled();
                    }
                });
            if (!queued)
            {
                _startupStructureSettleQueued = false;
            }
        }
        catch (...)
        {
            _startupStructureSettleQueued = false;
            LOG_CAUGHT_EXCEPTION();
        }
    }

    void TerminalPage::_OnStartupStructureSettled()
    {
        if (_startupActionReplayDepth > 0)
        {
            return;
        }

        for (const auto& tabId : std::exchange(_tabsAwaitingRestoredBindings, {}))
        {
            if (const auto tab = _FindTabByStableId(tabId))
            {
                _ReplayRestoredSessionBindings(tab);
            }
        }

    }

    safe_void_coroutine TerminalPage::CreateTabFromConnection(ITerminalConnection connection)
    {
        const auto strong = get_strong();
        auto settleStartupStructure = wil::scope_exit([this]() noexcept {
            _ScheduleStartupStructureSettled();
        });

        // This is the exact same logic as in ProcessStartupActions.
        if (_tabs.Size() > 0)
        {
            co_await wil::resume_foreground(Dispatcher(), CoreDispatcherPriority::Low);
        }

        NewTerminalArgs newTerminalArgs;

        if (const auto conpty = connection.try_as<ConptyConnection>())
        {
            newTerminalArgs.Commandline(conpty.Commandline());
            newTerminalArgs.TabTitle(conpty.StartingTitle());
        }

        // GH #12370: We absolutely cannot allow a defterm connection to
        // auto-elevate. Defterm doesn't work for elevated scenarios in the
        // first place. If we try accepting the connection, the spawning an
        // elevated version of the Terminal with that profile... that's a
        // recipe for disaster. We won't ever open up a tab in this window.
        newTerminalArgs.Elevate(false);

        const auto newPane = _MakePane(newTerminalArgs, nullptr, std::move(connection));
        newPane->WalkTree([](const auto& pane) {
            pane->FinalizeConfigurationGivenDefault();
        });
        _CreateNewTabFromPane(newPane);
    }

    // Method Description:
    // - Perform and steps that need to be done once our initial state is all
    //   set up. This includes entering fullscreen mode and firing our
    //   Initialized event.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    safe_void_coroutine TerminalPage::_CompleteInitialization()
    {
        _startupState = StartupState::Initialized;
        if (!_sidebarIntroductionTimer && !ApplicationState::SharedInstance().SidebarIntroductionShown())
        {
            _sidebarIntroductionTimer = Windows::UI::Xaml::DispatcherTimer{};
            _sidebarIntroductionTimer.Interval(std::chrono::seconds{ 1 });
            _sidebarIntroductionTimer.Tick([weak = get_weak()](auto&&, auto&&) {
                if (const auto page = weak.get())
                {
                    page->_TryShowSidebarIntroduction();
                }
            });
            _sidebarIntroductionTimer.Start();
        }
        // GH#11561: When we start up, our window is initially just a frame
        // with a transparent content area. We're gonna do all this startup
        // init on the UI thread, so the UI won't actually paint till it's
        // all done. This results in a few frames where the frame is
        // visible, before the page paints for the first time, before any
        // tabs appears, etc.
        //
        // To mitigate this, we're gonna wait for the UI thread to finish
        // everything it's gotta do for the initial init, and _then_ fire
        // our Initialized event. By waiting for everything else to finish
        // (CoreDispatcherPriority::Low), we let all the tabs and panes
        // actually get created. In the window layer, we're gonna cloak the
        // window till this event is fired, so we don't actually see this
        // frame until we're actually all ready to go.
        //
        // This will result in the window seemingly not loading as fast, but
        // it will actually take exactly the same amount of time before it's
        // usable.
        //
        // We also experimented with drawing a solid BG color before the
        // initialization is finished. However, there are still a few frames
        // after the frame is displayed before the XAML content first draws,
        // so that didn't actually resolve any issues.

        // agentrail: raise unconditionally — the sidebar-introduction path must
        // not swallow the Initialized event, or the window is never shown.
        Dispatcher().RunAsync(CoreDispatcherPriority::Low, [weak = get_weak()]() {
            if (auto self{ weak.get() })
            {
                self->Initialized.raise(*self, nullptr);
            }
        });
        co_return;
    }

    // Method Description:
    // - Show a dialog with "About" information. Displays the app's Display
    //   Name, version, getting started link, source code link, documentation link, release
    //   Notes link, send feedback link and privacy policy link.
    void TerminalPage::_ShowAboutDialog()
    {
        _ShowDialogHelper(L"AboutDialog");
    }

    bool TerminalPage::_ReleaseSidebarIntroduction(const bool shown)
    {
        _sidebarIntroductionLayoutRevoker.revoke();
        _sidebarIntroductionPopup = nullptr;
        _sidebarIntroductionDismissed |= shown;
        if (_sidebarIntroductionClaim)
        {
            try
            {
                ApplicationState::SharedInstance().EndSidebarIntroduction(_sidebarIntroductionClaim, _sidebarIntroductionDismissed);
                _sidebarIntroductionClaim = 0;
                _sidebarIntroductionPresented = false;
                _sidebarIntroductionDismissed = false;
                return true;
            }
            catch (...)
            {
                LOG_CAUGHT_EXCEPTION();
                _NotifySidebarPersistenceFailure();
                return false;
            }
        }
        return true;
    }

    void TerminalPage::_NotifySidebarPersistenceFailure()
    {
        if (_sidebarIntroductionShuttingDown || _windowPanesShutdown || _sidebarIntroductionWarningShown)
        {
            return;
        }
        _sidebarIntroductionWarningShown = true;
        auto warnings = winrt::single_threaded_vector<SettingsLoadWarnings>();
        warnings.Append(SettingsLoadWarnings::FailedToWriteToSettings);
        ShowLoadWarningsDialog.raise(*this, warnings.GetView());
    }

    void TerminalPage::_TryShowSidebarIntroduction()
    try
    {
        // The Win32 host closes Popup directly on WM_MOVE without closing TeachingTip.
        if (_sidebarIntroductionClaim && SidebarIntroductionTip().IsOpen() &&
            _sidebarIntroductionPopup && !_sidebarIntroductionPopup.IsOpen())
        {
            SidebarIntroductionTip().IsOpen(false);
            _ReleaseSidebarIntroduction(false);
            return;
        }
        if (_sidebarIntroductionClaim && _sidebarIntroductionDismissed)
        {
            if (_ReleaseSidebarIntroduction(true))
            {
                _sidebarIntroductionTimer.Stop();
            }
            return;
        }
        if (_sidebarIntroductionShuttingDown || _windowPanesShutdown || ApplicationState::SharedInstance().SidebarIntroductionShown())
        {
            _sidebarIntroductionTimer.Stop();
            _ReleaseSidebarIntroduction(false);
            return;
        }
        if (_sidebarIntroductionClaim)
        {
            // A popup that could not find a placement must leave this eligible
            // for another window (or a later usable layout).
            if (!SidebarIntroductionTip().IsOpen())
            {
                _ReleaseSidebarIntroduction(false);
            }
            else
            {
                _OnSidebarIntroductionPresented();
                if (_sidebarIntroductionClaim && !_sidebarIntroductionPresented && ++_sidebarIntroductionPresentationAttempts >= 3)
                {
                    SidebarIntroductionTip().IsOpen(false);
                    _ReleaseSidebarIntroduction(false);
                }
            }
            return;
        }
        if (!_visible || !_activated || _startupState != StartupState::Initialized ||
            _changingTabLayout || _tabs.Size() == 0)
        {
            return;
        }
        if ((CommandPaletteElement() && CommandPaletteElement().Visibility() == Visibility::Visible) ||
            (SuggestionsElement() && SuggestionsElement().Visibility() == Visibility::Visible))
        {
            return;
        }
        const auto root = XamlRoot();
        if (!root || Media::VisualTreeHelper::GetOpenPopupsForXamlRoot(root).Size() != 0)
        {
            return;
        }
        const auto tip = _PrepareSidebarIntroduction();
        if (!tip)
        {
            return;
        }
        try
        {
            _sidebarIntroductionClaim = ApplicationState::SharedInstance().TryBeginSidebarIntroduction();
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION();
            _NotifySidebarPersistenceFailure();
            return;
        }
        if (!_sidebarIntroductionClaim)
        {
            return;
        }
        _sidebarIntroductionWarningShown = false;
        _sidebarIntroductionPresentationAttempts = 0;
        _UpdateTeachingTipTheme(tip);
        tip.IsOpen(true);
        for (const auto& popup : Media::VisualTreeHelper::GetOpenPopupsForXamlRoot(root))
        {
            if (const auto content = popup.Child().try_as<FrameworkElement>())
            {
                _sidebarIntroductionLayoutRevoker = content.LayoutUpdated(winrt::auto_revoke, [weak = get_weak()](auto&&, auto&&) {
                    if (const auto page = weak.get())
                    {
                        page->_OnSidebarIntroductionPresented();
                    }
                });
                break;
            }
        }
        _OnSidebarIntroductionPresented();
    }
    catch (...)
    {
        LOG_CAUGHT_EXCEPTION();
        _ReleaseSidebarIntroduction(false);
    }

    MUX::Controls::TeachingTip TerminalPage::_PrepareSidebarIntroduction()
    {
        if ((_isVerticalLayout && !_tabStrip) ||
            (!_isVerticalLayout && (!_tabView || !_tabRow || _tabRow.Visibility() != Visibility::Visible)))
        {
            return nullptr;
        }
        const FrameworkElement tabBar = _isVerticalLayout ? _tabStrip.as<FrameworkElement>() : _tabView.as<FrameworkElement>();
        if (!tabBar || tabBar.Visibility() != Visibility::Visible ||
            tabBar.ActualWidth() <= 0 || tabBar.ActualHeight() <= 0)
        {
            return nullptr;
        }
        // Horizontal tabs can be hosted in the titlebar outside the page Root.
        const auto root = XamlRoot().Content().as<FrameworkElement>();
        const auto bounds = tabBar.TransformToVisual(root).TransformBounds(
            Windows::Foundation::Rect{ 0, 0, static_cast<float>(tabBar.ActualWidth()), static_cast<float>(tabBar.ActualHeight()) });
        if (bounds.X < 0 || bounds.Y < 0 || bounds.X + bounds.Width > root.ActualWidth() ||
            bounds.Y + bounds.Height > root.ActualHeight())
        {
            return nullptr;
        }
        const auto target = _isVerticalLayout ?
                                winrt::get_self<implementation::TabStrip>(_tabStrip)->SidebarIntroductionTarget() :
                                winrt::get_self<implementation::TabRowControl>(_tabRow)->HorizontalTabsIntroductionTarget();
        if (!target || target.Visibility() != Visibility::Visible ||
            target.ActualWidth() <= 0 || target.ActualHeight() <= 0)
        {
            return nullptr;
        }
        if (!_isVerticalLayout)
        {
            const auto items = _tabView.TabItems();
            const auto firstTab = items.Size() ? items.GetAt(0).try_as<FrameworkElement>() : nullptr;
            if (!firstTab || firstTab.Visibility() != Visibility::Visible ||
                firstTab.ActualWidth() <= 0 || firstTab.ActualHeight() <= 0)
            {
                return nullptr;
            }
            const auto firstTabBounds = firstTab.TransformToVisual(target.Parent().as<UIElement>()).TransformBounds(Windows::Foundation::Rect{ 0, 0, static_cast<float>(firstTab.ActualWidth()), static_cast<float>(firstTab.ActualHeight()) });
            Media::TranslateTransform position;
            position.X(_railOnRight ? firstTabBounds.X + firstTabBounds.Width - target.ActualWidth() : firstTabBounds.X);
            position.Y(firstTabBounds.Y + firstTabBounds.Height - target.ActualHeight());
            target.RenderTransform(position);
        }
        const auto titleKey = _isVerticalLayout ? L"SidebarIntroductionTitle" : L"HorizontalTabsIntroductionTitle";
        const auto descriptionKey = _isVerticalLayout ? L"SidebarIntroductionDescription" : L"HorizontalTabsIntroductionDescription";
        if (!HasLibraryResourceWithName(titleKey) || !HasLibraryResourceWithName(descriptionKey) ||
            !HasLibraryResourceWithName(L"SidebarIntroductionNewBadge") ||
            (!_isVerticalLayout && !HasLibraryResourceWithName(L"SwitchToVerticalTabsText")))
        {
            return nullptr;
        }
        const auto titleText = _isVerticalLayout ? RS_(L"SidebarIntroductionTitle") : RS_(L"HorizontalTabsIntroductionTitle");
        const auto description = _isVerticalLayout ?
                                     RS_(L"SidebarIntroductionDescription") :
                                     winrt::hstring{ RS_fmt(L"HorizontalTabsIntroductionDescription", RS_(L"SwitchToVerticalTabsText")) };
        const auto badge = RS_(L"SidebarIntroductionNewBadge");
        if (titleText.empty() || description.empty() || badge.empty())
        {
            return nullptr;
        }
        const auto tip = FindName(L"SidebarIntroductionTip").as<MUX::Controls::TeachingTip>();
        const auto content = tip.Content().as<FrameworkElement>();
        content.Width(_isVerticalLayout ? 290 : 300);
        const auto title = content.FindName(L"SidebarIntroductionTitleText").as<TextBlock>();
        title.MaxWidth(_isVerticalLayout ? 185 : 230);
        title.Text(titleText);
        content.FindName(L"SidebarIntroductionDescriptionText").as<TextBlock>().Text(description);
        content.FindName(L"SidebarIntroductionNewBadge").as<TextBlock>().Text(badge);
        tip.Target(target);
        tip.PreferredPlacement(_isVerticalLayout ? MUX::Controls::TeachingTipPlacementMode::Right : MUX::Controls::TeachingTipPlacementMode::BottomRight);
        return tip;
    }

    void TerminalPage::_OnSidebarIntroductionPresented()
    try
    {
        if (!_sidebarIntroductionClaim || _sidebarIntroductionPresented || !_visible || !_activated || !SidebarIntroductionTip().IsOpen())
        {
            return;
        }
        const auto content = SidebarIntroductionTip().Content().as<FrameworkElement>();
        const auto title = content.FindName(L"SidebarIntroductionTitleText").as<TextBlock>().Text();
        const auto subtitle = content.FindName(L"SidebarIntroductionDescriptionText").as<TextBlock>().Text();
        // WinUI 2 TeachingTip has no Opened event. Observe its popup's layout,
        // and verify the rendered title/subtitle without private template names.
        const auto popups = Media::VisualTreeHelper::GetOpenPopupsForXamlRoot(XamlRoot());
        for (const auto& popup : popups)
        {
            const auto content = popup.Child().try_as<FrameworkElement>();
            if (!popup.IsOpen() || !content || content.ActualWidth() <= 0 || content.ActualHeight() <= 0)
            {
                continue;
            }
            bool titleVisible = false;
            bool subtitleVisible = false;
            std::vector<DependencyObject> pending{ content };
            for (auto visited = 0; !pending.empty() && visited < 512; ++visited)
            {
                const auto element = pending.back();
                pending.pop_back();
                if (const auto text = element.try_as<TextBlock>();
                    text && text.Visibility() == Visibility::Visible && text.ActualWidth() > 0 && text.ActualHeight() > 0)
                {
                    titleVisible |= text.Text() == title;
                    subtitleVisible |= text.Text() == subtitle;
                }
                const auto children = Media::VisualTreeHelper::GetChildrenCount(element);
                for (auto child = 0; child < children; ++child)
                {
                    pending.emplace_back(Media::VisualTreeHelper::GetChild(element, child));
                }
            }
            if (titleVisible && subtitleVisible)
            {
                _sidebarIntroductionPopup = popup;
                _sidebarIntroductionPresented = true;
                _sidebarIntroductionLayoutRevoker.revoke();
                return;
            }
        }
    }
    catch (...)
    {
        LOG_CAUGHT_EXCEPTION();
        _ReleaseSidebarIntroduction(false);
    }

    void TerminalPage::_OnSidebarIntroductionClosed(const MUX::Controls::TeachingTip&, const IInspectable& args)
    {
        if (!_sidebarIntroductionClaim)
        {
            return;
        }
        const auto closed = args.try_as<MUX::Controls::TeachingTipClosedEventArgs>();
        const bool dismissed = closed && closed.Reason() != MUX::Controls::TeachingTipCloseReason::Programmatic;
        if (_ReleaseSidebarIntroduction(dismissed) && dismissed && _sidebarIntroductionTimer)
        {
            _sidebarIntroductionTimer.Stop();
        }
    }

    void TerminalPage::_OnSidebarIntroductionCloseButtonClick(const MUX::Controls::TeachingTip&, const IInspectable&)
    {
        if (_sidebarIntroductionClaim)
        {
            _sidebarIntroductionDismissed = true;
        }
    }

    void TerminalPage::WindowMoved()
    {
        if (_sidebarIntroductionClaim)
        {
            if (const auto tip = SidebarIntroductionTip(); tip && tip.IsOpen())
            {
                tip.IsOpen(false);
            }
            _ReleaseSidebarIntroduction(false);
        }
    }

    winrt::hstring TerminalPage::ApplicationDisplayName()
    {
        return CascadiaSettings::ApplicationDisplayName();
    }

    winrt::hstring TerminalPage::ApplicationVersion()
    {
        return CascadiaSettings::ApplicationVersion();
    }

    // Method Description:
    // - Helper to show a content dialog
    // - We only open a content dialog if there isn't one open already
    winrt::Windows::Foundation::IAsyncOperation<ContentDialogResult> TerminalPage::_ShowDialogHelper(const std::wstring_view& name)
    {
        if (auto presenter{ _dialogPresenter.get() })
        {
            co_return co_await presenter.ShowDialog(FindName(name).try_as<WUX::Controls::ContentDialog>());
        }
        co_return ContentDialogResult::None;
    }

    // Method Description:
    // - Displays the unified close confirmation dialog configured for the
    //   given scenario. Resets the "don't ask me again" checkbox before showing.
    //   If the user confirms and checked "don't ask me again", sets
    //   confirmOnClose to Never and writes settings to disk.
    // - Only one dialog can be visible at a time. If another dialog is visible
    //   when this is called, nothing happens. See _ShowDialog for details
    winrt::Windows::Foundation::IAsyncOperation<ContentDialogResult> TerminalPage::_ShowConfirmCloseDialog(ConfirmCloseDialogKind kind)
    {
        // Load the dialog (triggers x:Load) and configure its strings.
        const auto dialog = FindName(L"ConfirmCloseDialog").as<ContentDialog>();

        winrt::hstring title;
        winrt::hstring primary;
        switch (kind)
        {
        case ConfirmCloseDialogKind::CloseAll:
            title = RS_(L"ConfirmCloseDialog_CloseAllTitle");
            primary = RS_(L"ConfirmCloseDialog_CloseAllPrimary");
            break;
        case ConfirmCloseDialogKind::Window:
            title = RS_(L"ConfirmCloseDialog_WindowTitle");
            primary = RS_(L"ConfirmCloseDialog_WindowPrimary");
            break;
        case ConfirmCloseDialogKind::Tab:
            title = RS_(L"ConfirmCloseDialog_TabTitle");
            primary = RS_(L"ConfirmCloseDialog_TabPrimary");
            break;
        case ConfirmCloseDialogKind::MultiplePanes:
            title = RS_(L"ConfirmCloseDialog_MultiplePanesTitle");
            primary = RS_(L"ConfirmCloseDialog_MultiplePanesPrimary");
            break;
        case ConfirmCloseDialogKind::MultipleTabs:
            title = RS_(L"ConfirmCloseDialog_MultipleTabsTitle");
            primary = RS_(L"ConfirmCloseDialog_MultipleTabsPrimary");
            break;
        case ConfirmCloseDialogKind::Pane:
            title = RS_(L"ConfirmCloseDialog_PaneTitle");
            primary = RS_(L"ConfirmCloseDialog_PanePrimary");
            break;
        }
        dialog.Title(winrt::box_value(title));
        dialog.PrimaryButtonText(primary);
        dialog.CloseButtonText(RS_(L"ConfirmCloseDialog_Cancel"));

        // BODGY: After a ContentDialog is dismissed, FindName() can no longer
        // resolve children inside it. Use Content() to get the checkbox directly.
        const auto checkbox = dialog.Content().as<CheckBox>();
        checkbox.IsChecked(false);

        auto result = ContentDialogResult::None;
        if (auto presenter{ _dialogPresenter.get() })
        {
            const auto weak = get_weak();
            result = co_await presenter.ShowDialog(dialog);

            // ShowDialog blocks until the dialog is dismissed, so it is
            // possible for `this` to be torn down while we wait. Re-acquire
            // a strong reference before touching any of our state.
            const auto strong = weak.get();
            if (!strong)
            {
                co_return ContentDialogResult::None;
            }

            if (result == ContentDialogResult::Primary && checkbox.IsChecked().Value())
            {
                _settings.GlobalSettings().ConfirmOnClose(ConfirmOnClose::Never);
                _settings.WriteSettingsToDisk();
            }
        }

        co_return result;
    }

    // Method Description:
    // - Displays a dialog for warnings found while closing the terminal tab marked as read-only
    winrt::Windows::Foundation::IAsyncOperation<ContentDialogResult> TerminalPage::_ShowCloseReadOnlyDialog()
    {
        return _ShowDialogHelper(L"CloseReadOnlyDialog");
    }

    // Method Description:
    // - Displays a dialog to warn the user about the fact that the text that
    //   they are trying to paste contains the "new line" character which can
    //   have the effect of starting commands without the user's knowledge if
    //   it is pasted on a shell where the "new line" character marks the end
    //   of a command.
    // - Only one dialog can be visible at a time. If another dialog is visible
    //   when this is called, nothing happens. See _ShowDialog for details
    winrt::Windows::Foundation::IAsyncOperation<ContentDialogResult> TerminalPage::_ShowMultiLinePasteWarningDialog()
    {
        return _ShowDialogHelper(L"MultiLinePasteDialog");
    }

    // Method Description:
    // - Displays a dialog to warn the user about the fact that the text that
    //   they are trying to paste is very long, in case they did not mean to
    //   paste it but pressed the paste shortcut by accident.
    // - Only one dialog can be visible at a time. If another dialog is visible
    //   when this is called, nothing happens. See _ShowDialog for details
    winrt::Windows::Foundation::IAsyncOperation<ContentDialogResult> TerminalPage::_ShowLargePasteWarningDialog()
    {
        return _ShowDialogHelper(L"LargePasteDialog");
    }

    // Method Description:
    // - Builds the flyout (dropdown) attached to the new tab button, and
    //   attaches it to the button. Populates the flyout with one entry per
    //   Profile, displaying the profile's name. Clicking each flyout item will
    //   open a new tab with that profile.
    //   Below the profiles are the static menu items: settings, command palette
    void TerminalPage::_CreateNewTabFlyout()
    {
        auto newTabFlyout = WUX::Controls::MenuFlyout{};
        newTabFlyout.Placement(WUX::Controls::Primitives::FlyoutPlacementMode::BottomEdgeAlignedLeft);

        // Create profile entries from the NewTabMenu configuration using a
        // recursive helper function. This returns a std::vector of FlyoutItemBases,
        // that we then add to our Flyout.
        auto entries = ::Microsoft::Terminal::NewTabMenu::GroupDefaultProfiles(_settings.GlobalSettings().NewTabMenu());
        auto items = _CreateNewTabFlyoutItems(entries);
        for (const auto& item : items)
        {
            newTabFlyout.Items().Append(item);
        }

        // add menu separator
        auto separatorItem = WUX::Controls::MenuFlyoutSeparator{};
        newTabFlyout.Items().Append(separatorItem);

        // add static items
        {
            // Create the settings button.
            auto settingsItem = WUX::Controls::MenuFlyoutItem{};
            settingsItem.Text(RS_(L"SettingsMenuItem"));
            const auto settingsToolTip = RS_(L"SettingsToolTip");

            WUX::Controls::ToolTipService::SetToolTip(settingsItem, box_value(settingsToolTip));
            Automation::AutomationProperties::SetHelpText(settingsItem, settingsToolTip);

            WUX::Controls::SymbolIcon ico{};
            ico.Symbol(WUX::Controls::Symbol::Setting);
            settingsItem.Icon(ico);

            settingsItem.Click({ this, &TerminalPage::_SettingsButtonOnClick });
            newTabFlyout.Items().Append(settingsItem);

            auto actionMap = _settings.ActionMap();
            const auto settingsKeyChord{ actionMap.GetKeyBindingForAction(L"Terminal.OpenSettingsUI") };
            if (settingsKeyChord)
            {
                _SetAcceleratorForMenuItem(settingsItem, settingsKeyChord);
            }

            // Create the command palette button.
            auto commandPaletteFlyout = WUX::Controls::MenuFlyoutItem{};
            commandPaletteFlyout.Text(RS_(L"CommandPaletteMenuItem"));
            const auto commandPaletteToolTip = RS_(L"CommandPaletteToolTip");

            WUX::Controls::ToolTipService::SetToolTip(commandPaletteFlyout, box_value(commandPaletteToolTip));
            Automation::AutomationProperties::SetHelpText(commandPaletteFlyout, commandPaletteToolTip);

            WUX::Controls::FontIcon commandPaletteIcon{};
            commandPaletteIcon.Glyph(L"\xE945");
            commandPaletteIcon.FontFamily(Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
            commandPaletteFlyout.Icon(commandPaletteIcon);

            commandPaletteFlyout.Click({ this, &TerminalPage::_CommandPaletteButtonOnClick });
            newTabFlyout.Items().Append(commandPaletteFlyout);

            const auto commandPaletteKeyChord{ actionMap.GetKeyBindingForAction(L"Terminal.ToggleCommandPalette") };
            if (commandPaletteKeyChord)
            {
                _SetAcceleratorForMenuItem(commandPaletteFlyout, commandPaletteKeyChord);
            }

            // Create the about button.
            auto aboutFlyout = WUX::Controls::MenuFlyoutItem{};
            aboutFlyout.Text(RS_(L"AboutMenuItem"));
            const auto aboutToolTip = RS_(L"AboutToolTip");

            WUX::Controls::ToolTipService::SetToolTip(aboutFlyout, box_value(aboutToolTip));
            Automation::AutomationProperties::SetHelpText(aboutFlyout, aboutToolTip);

            WUX::Controls::SymbolIcon aboutIcon{};
            aboutIcon.Symbol(WUX::Controls::Symbol::Help);
            aboutFlyout.Icon(aboutIcon);

            aboutFlyout.Click({ this, &TerminalPage::_AboutButtonOnClick });
            newTabFlyout.Items().Append(aboutFlyout);
        }

        // Before opening the fly-out set focus on the current tab
        // so no matter how fly-out is closed later on the focus will return to some tab.
        // We cannot do it on closing because if the window loses focus (alt+tab)
        // the closing event is not fired.
        // It is important to set the focus on the tab
        // Since the previous focus location might be discarded in the background,
        // e.g., the command palette will be dismissed by the menu,
        // and then closing the fly-out will move the focus to wrong location.
        newTabFlyout.Opening([weakThis{ get_weak() }](auto&&, auto&&) {
            if (auto page{ weakThis.get() })
            {
                page->_FocusCurrentTab(true);

                TraceLoggingWrite(
                    g_hTerminalAppProvider,
                    "NewTabMenuOpened",
                    TraceLoggingDescription("Event emitted when the new tab menu is opened"),
                    TraceLoggingValue(page->NumberOfTabs(), "TabCount", "The Count of tabs currently opened in this window"),
                    TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                    TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
            }
        });
        // Necessary for fly-out sub items to get focus on a tab before collapsing. Related to #15049
        newTabFlyout.Closing([weakThis{ get_weak() }](auto&&, auto&&) {
            if (auto page{ weakThis.get() })
            {
                if (!page->_commandPaletteIs(Visibility::Visible))
                {
                    page->_FocusCurrentTab(true);
                }

                TraceLoggingWrite(
                    g_hTerminalAppProvider,
                    "NewTabMenuClosed",
                    TraceLoggingDescription("Event emitted when the new tab menu is closed"),
                    TraceLoggingValue(page->NumberOfTabs(), "TabCount", "The Count of tabs currently opened in this window"),
                    TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                    TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
            }
        });
        _horizontalNewTabButton.Flyout(newTabFlyout);
        _verticalNewTabButton.Flyout(newTabFlyout);
    }

    // Method Description:
    // - For a given list of tab menu entries, this method will create the corresponding
    //   list of flyout items. This is a recursive method that calls itself when it comes
    //   across a folder entry.
    std::vector<WUX::Controls::MenuFlyoutItemBase> TerminalPage::_CreateNewTabFlyoutItems(IVector<NewTabMenuEntry> entries)
    {
        std::vector<WUX::Controls::MenuFlyoutItemBase> items;

        if (entries == nullptr || entries.Size() == 0)
        {
            return items;
        }

        for (const auto& entry : entries)
        {
            if (entry == nullptr)
            {
                continue;
            }

            switch (entry.Type())
            {
            case NewTabMenuEntryType::Separator:
            {
                items.push_back(WUX::Controls::MenuFlyoutSeparator{});
                break;
            }
            // A folder has a custom name and icon, and has a number of entries that require
            // us to call this method recursively.
            case NewTabMenuEntryType::Folder:
            {
                const auto folderEntry = entry.as<FolderEntry>();
                const auto folderEntries = folderEntry.Entries();

                // If the folder is empty, we should skip the entry if AllowEmpty is false, or
                // when the folder should inline.
                // The IsEmpty check includes semantics for nested (empty) folders
                if (folderEntries.Size() == 0 && (!folderEntry.AllowEmpty() || folderEntry.Inlining() == FolderEntryInlining::Auto))
                {
                    break;
                }

                // Recursively generate flyout items
                auto folderEntryItems = _CreateNewTabFlyoutItems(folderEntries);

                // If the folder should auto-inline and there is only one item, do so.
                if (folderEntry.Inlining() == FolderEntryInlining::Auto && folderEntryItems.size() == 1)
                {
                    for (auto const& folderEntryItem : folderEntryItems)
                    {
                        items.push_back(folderEntryItem);
                    }

                    break;
                }

                // Otherwise, create a flyout
                auto folderItem = WUX::Controls::MenuFlyoutSubItem{};
                folderItem.Text(folderEntry.Name());

                auto icon = _CreateNewTabFlyoutIcon(folderEntry.Icon().Resolved());
                folderItem.Icon(icon);

                for (const auto& folderEntryItem : folderEntryItems)
                {
                    folderItem.Items().Append(folderEntryItem);
                }

                // If the folder is empty, and by now we know we set AllowEmpty to true,
                // create a placeholder item here
                if (folderEntries.Size() == 0)
                {
                    auto placeholder = WUX::Controls::MenuFlyoutItem{};
                    placeholder.Text(RS_(L"NewTabMenuFolderEmpty"));
                    placeholder.IsEnabled(false);

                    folderItem.Items().Append(placeholder);
                }

                items.push_back(folderItem);
                break;
            }
            // Any "collection entry" will simply make us add each profile in the collection
            // separately. This collection is stored as a map <int, Profile>, so the correct
            // profile index is already known.
            case NewTabMenuEntryType::RemainingProfiles:
            case NewTabMenuEntryType::MatchProfiles:
            {
                const auto remainingProfilesEntry = entry.as<ProfileCollectionEntry>();
                if (remainingProfilesEntry.Profiles() == nullptr)
                {
                    break;
                }

                for (auto&& [profileIndex, remainingProfile] : remainingProfilesEntry.Profiles())
                {
                    items.push_back(_CreateNewTabFlyoutProfile(remainingProfile, profileIndex, {}));
                }

                break;
            }
            // A single profile, the profile index is also given in the entry
            case NewTabMenuEntryType::Profile:
            {
                const auto profileEntry = entry.as<ProfileEntry>();
                if (profileEntry.Profile() == nullptr)
                {
                    break;
                }

                auto profileItem = _CreateNewTabFlyoutProfile(profileEntry.Profile(), profileEntry.ProfileIndex(), profileEntry.Icon().Resolved());
                items.push_back(profileItem);
                break;
            }
            case NewTabMenuEntryType::Action:
            {
                const auto actionEntry = entry.as<ActionEntry>();
                const auto actionId = actionEntry.ActionId();
                if (_settings.ActionMap().GetActionByID(actionId))
                {
                    auto actionItem = _CreateNewTabFlyoutAction(actionId, actionEntry.Icon().Resolved());
                    items.push_back(actionItem);
                }

                break;
            }
            }
        }

        return items;
    }

    // Method Description:
    // - This method creates a flyout menu item for a given profile with the given index.
    //   It makes sure to set the correct icon, keybinding, and click-action.
    WUX::Controls::MenuFlyoutItem TerminalPage::_CreateNewTabFlyoutProfile(const Profile profile, int profileIndex, const winrt::hstring& iconPathOverride)
    {
        auto profileMenuItem = WUX::Controls::MenuFlyoutItem{};

        // Add the keyboard shortcuts based on the number of profiles defined
        // Look for a keychord that is bound to the equivalent
        // NewTab(ProfileIndex=N) action
        NewTerminalArgs newTerminalArgs{ profileIndex };
        NewTabArgs newTabArgs{ newTerminalArgs };
        const auto id = fmt::format(FMT_COMPILE(L"Terminal.OpenNewTabProfile{}"), profileIndex);
        const auto profileKeyChord{ _settings.ActionMap().GetKeyBindingForAction(id) };

        // make sure we find one to display
        if (profileKeyChord)
        {
            _SetAcceleratorForMenuItem(profileMenuItem, profileKeyChord);
        }

        auto profileName = profile.Name();
        profileMenuItem.Text(profileName);

        // If a custom icon path has been specified, set it as the icon for
        // this flyout item. Otherwise, if an icon is set for this profile, set that icon
        // for this flyout item.
        const auto& iconPath = iconPathOverride.empty() ? profile.Icon().Resolved() : iconPathOverride;
        if (!iconPath.empty())
        {
            const auto icon = _CreateNewTabFlyoutIcon(iconPath);
            profileMenuItem.Icon(icon);
            if (const auto image = icon.try_as<winrt::MUX::Controls::ImageIcon>())
            {
                if (const auto source = image.Source().try_as<WUX::Media::Imaging::SvgImageSource>())
                {
                    // The menu's IconContent foreground states must not tint SVG artwork.
                    profileMenuItem.Loaded([source](const auto& sender, const auto&) {
                        const auto item = sender.template as<WUX::Controls::MenuFlyoutItem>();
                        const auto root = WUX::Media::VisualTreeHelper::GetChild(item, 0).as<FrameworkElement>();
                        const auto host = root.FindName(L"IconContent").as<ContentPresenter>();
                        WUX::Controls::Image artwork;
                        artwork.Source(source);
                        artwork.Width(16);
                        artwork.Height(16);
                        artwork.Stretch(WUX::Media::Stretch::Uniform);
                        artwork.IsHitTestVisible(false);
                        Automation::AutomationProperties::SetAccessibilityView(artwork, Automation::Peers::AccessibilityView::Raw);
                        host.Content(artwork);
                    });
                }
            }
        }

        if (profile.Guid() == _settings.GlobalSettings().DefaultProfile())
        {
            // Contrast the default profile with others in font weight.
            profileMenuItem.FontWeight(FontWeights::Bold());
        }

        auto newTabRun = WUX::Documents::Run();
        newTabRun.Text(RS_(L"NewTabRun/Text"));
        auto newPaneRun = WUX::Documents::Run();
        newPaneRun.Text(RS_(L"NewPaneRun/Text"));
        newPaneRun.FontStyle(FontStyle::Italic);
        auto newWindowRun = WUX::Documents::Run();
        newWindowRun.Text(RS_(L"NewWindowRun/Text"));
        newWindowRun.FontStyle(FontStyle::Italic);
        auto elevatedRun = WUX::Documents::Run();
        elevatedRun.Text(RS_(L"ElevatedRun/Text"));
        elevatedRun.FontStyle(FontStyle::Italic);

        auto textBlock = WUX::Controls::TextBlock{};
        textBlock.Inlines().Append(newTabRun);
        textBlock.Inlines().Append(WUX::Documents::LineBreak{});
        textBlock.Inlines().Append(newPaneRun);
        textBlock.Inlines().Append(WUX::Documents::LineBreak{});
        textBlock.Inlines().Append(newWindowRun);
        textBlock.Inlines().Append(WUX::Documents::LineBreak{});
        textBlock.Inlines().Append(elevatedRun);

        auto toolTip = WUX::Controls::ToolTip{};
        toolTip.Content(textBlock);
        WUX::Controls::ToolTipService::SetToolTip(profileMenuItem, toolTip);

        profileMenuItem.Click([profileIndex, weakThis{ get_weak() }](auto&&, auto&&) {
            if (auto page{ weakThis.get() })
            {
                TraceLoggingWrite(
                    g_hTerminalAppProvider,
                    "NewTabMenuItemClicked",
                    TraceLoggingDescription("Event emitted when an item from the new tab menu is invoked"),
                    TraceLoggingValue(page->NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
                    TraceLoggingValue("Profile", "ItemType", "The type of item that was clicked in the new tab menu"),
                    TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                    TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

                NewTerminalArgs newTerminalArgs{ profileIndex };
                page->_OpenNewTerminalViaDropdown(newTerminalArgs);
            }
        });

        // Using the static method on the base class seems to do what we want in terms of placement.
        WUX::Controls::Primitives::FlyoutBase::SetAttachedFlyout(profileMenuItem, _CreateRunAsAdminFlyout(profileIndex));

        // Since we are not setting the ContextFlyout property of the item we have to handle the ContextRequested event
        // and rely on the base class to show our menu.
        profileMenuItem.ContextRequested([profileMenuItem](auto&&, auto&&) {
            WUX::Controls::Primitives::FlyoutBase::ShowAttachedFlyout(profileMenuItem);
        });

        return profileMenuItem;
    }

    // Method Description:
    // - This method creates a flyout menu item for a given action
    //   It makes sure to set the correct icon, keybinding, and click-action.
    WUX::Controls::MenuFlyoutItem TerminalPage::_CreateNewTabFlyoutAction(const winrt::hstring& actionId, const winrt::hstring& iconPathOverride)
    {
        auto actionMenuItem = WUX::Controls::MenuFlyoutItem{};
        const auto action{ _settings.ActionMap().GetActionByID(actionId) };
        const auto actionKeyChord{ _settings.ActionMap().GetKeyBindingForAction(actionId) };

        if (actionKeyChord)
        {
            _SetAcceleratorForMenuItem(actionMenuItem, actionKeyChord);
        }

        actionMenuItem.Text(action.Name());

        // If a custom icon path has been specified, set it as the icon for
        // this flyout item. Otherwise, if an icon is set for this action, set that icon
        // for this flyout item.
        const auto& iconPath = iconPathOverride.empty() ? action.Icon().Resolved() : iconPathOverride;
        if (!iconPath.empty())
        {
            const auto icon = _CreateNewTabFlyoutIcon(iconPath);
            actionMenuItem.Icon(icon);
        }

        actionMenuItem.Click([action, weakThis{ get_weak() }](auto&&, auto&&) {
            if (auto page{ weakThis.get() })
            {
                TraceLoggingWrite(
                    g_hTerminalAppProvider,
                    "NewTabMenuItemClicked",
                    TraceLoggingDescription("Event emitted when an item from the new tab menu is invoked"),
                    TraceLoggingValue(page->NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
                    TraceLoggingValue("Action", "ItemType", "The type of item that was clicked in the new tab menu"),
                    TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                    TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

                page->_actionDispatch->DoAction(action.ActionAndArgs());
            }
        });

        return actionMenuItem;
    }

    // Method Description:
    // - Helper method to create an IconElement that can be passed to MenuFlyoutItems and
    //   MenuFlyoutSubItems
    IconElement TerminalPage::_CreateNewTabFlyoutIcon(const winrt::hstring& iconSource)
    {
        if (iconSource.empty())
        {
            return nullptr;
        }

        auto icon = UI::IconPathConverter::IconWUX(iconSource);
        Automation::AutomationProperties::SetAccessibilityView(icon, Automation::Peers::AccessibilityView::Raw);

        return icon;
    }

    // Function Description:
    // Called when the openNewTabDropdown keybinding is used.
    // Shows the dropdown flyout.
    void TerminalPage::_OpenNewTabDropdown()
    {
        _newTabButton.Flyout().ShowAt(_newTabButton);
    }

    void TerminalPage::_OpenNewTerminalViaDropdown(const NewTerminalArgs newTerminalArgs)
    {
        // if alt is pressed, open a pane
        const auto window = CoreWindow::GetForCurrentThread();
        const auto rAltState = window.GetKeyState(VirtualKey::RightMenu);
        const auto lAltState = window.GetKeyState(VirtualKey::LeftMenu);
        const auto altPressed = WI_IsFlagSet(lAltState, CoreVirtualKeyStates::Down) ||
                                WI_IsFlagSet(rAltState, CoreVirtualKeyStates::Down);

        const auto shiftState{ window.GetKeyState(VirtualKey::Shift) };
        const auto rShiftState = window.GetKeyState(VirtualKey::RightShift);
        const auto lShiftState = window.GetKeyState(VirtualKey::LeftShift);
        const auto shiftPressed{ WI_IsFlagSet(shiftState, CoreVirtualKeyStates::Down) ||
                                 WI_IsFlagSet(lShiftState, CoreVirtualKeyStates::Down) ||
                                 WI_IsFlagSet(rShiftState, CoreVirtualKeyStates::Down) };

        const auto ctrlState{ window.GetKeyState(VirtualKey::Control) };
        const auto rCtrlState = window.GetKeyState(VirtualKey::RightControl);
        const auto lCtrlState = window.GetKeyState(VirtualKey::LeftControl);
        const auto ctrlPressed{ WI_IsFlagSet(ctrlState, CoreVirtualKeyStates::Down) ||
                                WI_IsFlagSet(rCtrlState, CoreVirtualKeyStates::Down) ||
                                WI_IsFlagSet(lCtrlState, CoreVirtualKeyStates::Down) };

        // Check for DebugTap
        auto debugTap = this->_settings.GlobalSettings().DebugFeaturesEnabled() &&
                        WI_IsFlagSet(lAltState, CoreVirtualKeyStates::Down) &&
                        WI_IsFlagSet(rAltState, CoreVirtualKeyStates::Down);

        const auto dispatchToElevatedWindow = ctrlPressed && !IsRunningElevated();

        _OpenNewTerminalViaDropdown(newTerminalArgs, altPressed, shiftPressed, dispatchToElevatedWindow, debugTap);
    }

    void TerminalPage::_OpenNewTerminalViaDropdown(const NewTerminalArgs newTerminalArgs,
                                                   const bool altPressed,
                                                   const bool shiftPressed,
                                                   const bool dispatchToElevatedWindow,
                                                   const bool debugTap)
    {
        auto sessionType = "";
        if ((shiftPressed || dispatchToElevatedWindow) && !debugTap)
        {
            // Manually fill in the evaluated profile.
            if (newTerminalArgs.ProfileIndex() != nullptr)
            {
                // We want to promote the index to a GUID because there is no "launch to profile index" command.
                const auto profile = _settings.GetProfileForArgs(newTerminalArgs);
                if (profile)
                {
                    newTerminalArgs.Profile(::Microsoft::Console::Utils::GuidToString(profile.Guid()));
                    newTerminalArgs.StartingDirectory(_evaluatePathForCwd(profile.EvaluatedStartingDirectory()));
                }
            }

            if (dispatchToElevatedWindow)
            {
                _OpenElevatedWT(newTerminalArgs);
                sessionType = "ElevatedWindow";
            }
            else
            {
                _OpenNewWindow(newTerminalArgs);
                sessionType = "Window";
            }
        }
        else
        {
            const auto split = altPressed && !debugTap;
            const auto contentArgs = split ?
                                         _PrepareSplitDirectory(_GetFocusedTabImpl(), newTerminalArgs, false) :
                                         newTerminalArgs.as<INewContentArgs>();
            const auto previousSource = std::exchange(_sidebarLaunchSource,
                                                      _isVerticalLayout && _isVerticalRailVisible && _startupActionReplayDepth == 0 ? (split ? "split" : "plus") : "other");
            auto restoreSource = wil::scope_exit([&]() noexcept { _sidebarLaunchSource = previousSource; });
            const auto newPane = _MakePane(contentArgs);
            restoreSource.reset();
            // If the newTerminalArgs caused us to open an elevated window
            // instead of creating a pane, it may have returned nullptr. Just do
            // nothing then.
            if (!newPane)
            {
                return;
            }
            if (split)
            {
                this->_SplitPane(_GetFocusedTabImpl(),
                                 SplitDirection::Automatic,
                                 0.5f,
                                 newPane);
                sessionType = "Pane";
            }
            else
            {
                if (_CreateNewTabFromPane(newPane) && _isVerticalLayout)
                {
                    _ClearTabSearch();
                }
                sessionType = "Tab";
            }
        }

        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "NewTabMenuCreatedNewTerminalSession",
            TraceLoggingDescription("Event emitted when a new terminal was created via the new tab menu"),
            TraceLoggingUInt32(NumberOfTabs(), "NewTabCount", "The count of tabs currently opened in this window"),
            TraceLoggingValue(sessionType, "SessionType", "The type of session that was created"),
            TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
            TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
    }

    std::wstring TerminalPage::_evaluatePathForCwd(const std::wstring_view path)
    {
        return Utils::EvaluateStartingDirectory(_WindowProperties.VirtualWorkingDirectory(), path);
    }

    // Method Description:
    // - Creates a new connection based on the profile settings
    // Arguments:
    // - the profile we want the settings from
    // - the terminal settings
    // Return value:
    // - the desired connection
    TerminalConnection::ITerminalConnection TerminalPage::_CreateConnectionFromSettings(Profile profile,
                                                                                        IControlSettings settings,
                                                                                        const bool inheritCursor)
    {
        static const auto textMeasurement = [&]() -> std::wstring_view {
            switch (_settings.GlobalSettings().TextMeasurement())
            {
            case TextMeasurement::Graphemes:
                return L"graphemes";
            case TextMeasurement::Wcswidth:
                return L"wcswidth";
            case TextMeasurement::Console:
                return L"console";
            default:
                return {};
            }
        }();
        static const auto ambiguousIsWide = [&]() -> bool {
            return _settings.GlobalSettings().AmbiguousWidth() == AmbiguousWidth::Wide;
        }();

        TerminalConnection::ITerminalConnection connection{ nullptr };

        auto connectionType = profile.ConnectionType();
        Windows::Foundation::Collections::ValueSet valueSet;

        if (connectionType == TerminalConnection::AzureConnection::ConnectionType() &&
            TerminalConnection::AzureConnection::IsAzureConnectionAvailable())
        {
            connection = TerminalConnection::AzureConnection{};
            valueSet = TerminalConnection::ConptyConnection::CreateSettings(winrt::hstring{},
                                                                            L".",
                                                                            L"Azure",
                                                                            false,
                                                                            L"",
                                                                            nullptr,
                                                                            settings.InitialRows(),
                                                                            settings.InitialCols(),
                                                                            winrt::guid(),
                                                                            profile.Guid());
        }

        else
        {
            auto settingsInternal{ winrt::get_self<Settings::TerminalSettings>(settings) };
            auto environment = settingsInternal->EnvironmentVariables();
            HRESULT startupError = S_OK;
            winrt::hstring startupErrorMessage;
            // Update the path to be relative to whatever our CWD is.
            //
            // Refer to the examples in
            // https://en.cppreference.com/w/cpp/filesystem/path/append
            //
            // We need to do this here, to ensure we tell the ConptyConnection
            // the correct starting path. If we're being invoked from another
            // terminal instance (e.g. `wt -w 0 -d .`), then we have switched our
            // CWD to the provided path. We should treat the StartingDirectory
            // as relative to the current CWD.
            //
            // The connection must be informed of the current CWD on
            // construction, because the connection might not spawn the child
            // process until later, on another thread, after we've already
            // restored the CWD to its original value.
            auto newWorkingDirectory{ _evaluatePathForCwd(settings.StartingDirectory()) };
            connection = TerminalConnection::ConptyConnection{};
            valueSet = TerminalConnection::ConptyConnection::CreateSettings(settings.Commandline(),
                                                                            newWorkingDirectory,
                                                                            settings.StartingTitle(),
                                                                            settingsInternal->ReloadEnvironmentVariables(),
                                                                            _WindowProperties.VirtualEnvVars(),
                                                                            environment,
                                                                            settings.InitialRows(),
                                                                            settings.InitialCols(),
                                                                            winrt::guid(),
                                                                            profile.Guid());

            if (FAILED(startupError))
            {
                // Defer the failure until Start so the pane can display it without launching a process.
                valueSet.Insert(L"startupError", Windows::Foundation::PropertyValue::CreateInt32(startupError));
                valueSet.Insert(L"startupErrorMessage", Windows::Foundation::PropertyValue::CreateString(startupErrorMessage));
            }

            if (inheritCursor)
            {
                valueSet.Insert(L"inheritCursor", Windows::Foundation::PropertyValue::CreateBoolean(true));
            }
        }

        if (!textMeasurement.empty())
        {
            valueSet.Insert(L"textMeasurement", Windows::Foundation::PropertyValue::CreateString(textMeasurement));
        }
        if (ambiguousIsWide)
        {
            valueSet.Insert(L"ambiguousIsWide", Windows::Foundation::PropertyValue::CreateBoolean(true));
        }

        if (const auto id = settings.SessionId(); id != winrt::guid{})
        {
            valueSet.Insert(L"sessionId", Windows::Foundation::PropertyValue::CreateGuid(id));
        }

        connection.Initialize(valueSet);
        const auto defaultProfile = profile.Guid() == _settings.GlobalSettings().DefaultProfile();
        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "ConnectionCreated",
            TraceLoggingDescription("Event emitted upon the creation of a connection"),
            TraceLoggingGuid(connectionType, "ConnectionTypeGuid", "The type of the connection"),
            TraceLoggingGuid(profile.Guid(), "ProfileGuid", "The profile's GUID"),
            TraceLoggingGuid(connection.SessionId(), "SessionGuid", "The WT_SESSION's GUID"),
            TraceLoggingString(_sidebarLaunchSource, "LaunchSource"),
            TraceLoggingBool(defaultProfile, "IsDefaultProfile"),
            TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
            TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

        return connection;
    }

    TerminalConnection::ITerminalConnection TerminalPage::_duplicateConnectionForRestart(const TerminalApp::TerminalPaneContent& paneContent)
    {
        if (paneContent == nullptr)
        {
            return nullptr;
        }

        const auto& control{ paneContent.GetTermControl() };
        if (control == nullptr)
        {
            return nullptr;
        }
        const auto& connection = control.Connection();
        auto profile{ paneContent.GetProfile() };

        Settings::TerminalSettingsCreateResult controlSettings{ nullptr };

        if (profile)
        {
            // TODO GH#5047 If we cache the NewTerminalArgs, we no longer need to do this.
            profile = GetClosestProfileForDuplicationOfProfile(profile);
            controlSettings = Settings::TerminalSettings::CreateWithProfile(_settings, profile);
            // Replace the Starting directory with the CWD, if given
            const auto workingDirectory = control.WorkingDirectory();
            if (Utils::IsValidDirectory(workingDirectory.c_str()))
            {
                controlSettings.DefaultSettings()->StartingDirectory(workingDirectory);
            }

            // To facilitate restarting defterm connections: grab the original
            // commandline out of the connection and shove that back into the
            // settings.
            if (const auto& conpty{ connection.try_as<TerminalConnection::ConptyConnection>() })
            {
                controlSettings.DefaultSettings()->Commandline(conpty.Commandline());
            }
        }

        return _CreateConnectionFromSettings(profile, *controlSettings.DefaultSettings(), true);
    }

    // Method Description:
    // - Called when the settings button is clicked. Launches a background
    //   thread to open the settings file in the default JSON editor.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::_SettingsButtonOnClick(const IInspectable&,
                                              const RoutedEventArgs&)
    {
        const auto window = CoreWindow::GetForCurrentThread();

        // check alt state
        const auto rAltState{ window.GetKeyState(VirtualKey::RightMenu) };
        const auto lAltState{ window.GetKeyState(VirtualKey::LeftMenu) };
        const auto altPressed{ WI_IsFlagSet(lAltState, CoreVirtualKeyStates::Down) ||
                               WI_IsFlagSet(rAltState, CoreVirtualKeyStates::Down) };

        // check shift state
        const auto shiftState{ window.GetKeyState(VirtualKey::Shift) };
        const auto lShiftState{ window.GetKeyState(VirtualKey::LeftShift) };
        const auto rShiftState{ window.GetKeyState(VirtualKey::RightShift) };
        const auto shiftPressed{ WI_IsFlagSet(shiftState, CoreVirtualKeyStates::Down) ||
                                 WI_IsFlagSet(lShiftState, CoreVirtualKeyStates::Down) ||
                                 WI_IsFlagSet(rShiftState, CoreVirtualKeyStates::Down) };

        auto target{ SettingsTarget::SettingsUI };
        if (shiftPressed)
        {
            target = SettingsTarget::SettingsFile;
        }
        else if (altPressed)
        {
            target = SettingsTarget::DefaultsFile;
        }

        const auto targetAsString = [&target]() {
            switch (target)
            {
            case SettingsTarget::SettingsFile:
                return "SettingsFile";
            case SettingsTarget::DefaultsFile:
                return "DefaultsFile";
            case SettingsTarget::SettingsUI:
            default:
                return "UI";
            }
        }();

        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "NewTabMenuItemClicked",
            TraceLoggingDescription("Event emitted when an item from the new tab menu is invoked"),
            TraceLoggingUInt32(NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
            TraceLoggingValue("Settings", "ItemType", "The type of item that was clicked in the new tab menu"),
            TraceLoggingValue(targetAsString, "SettingsTarget", "The target settings file or UI"),
            TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
            TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

        _LaunchSettings(target);
    }

    // Method Description:
    // - Called when the command palette button is clicked. Opens the command palette.
    void TerminalPage::_CommandPaletteButtonOnClick(const IInspectable&,
                                                    const RoutedEventArgs&)
    {
        auto p = LoadCommandPalette();
        p.EnableCommandPaletteMode(CommandPaletteLaunchMode::Action);
        p.Visibility(Visibility::Visible);

        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "NewTabMenuItemClicked",
            TraceLoggingDescription("Event emitted when an item from the new tab menu is invoked"),
            TraceLoggingUInt32(NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
            TraceLoggingValue("CommandPalette", "ItemType", "The type of item that was clicked in the new tab menu"),
            TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
            TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
    }

    // Method Description:
    // - Called when the about button is clicked. See _ShowAboutDialog for more info.
    // Arguments:
    // - <unused>
    // Return Value:
    // - <none>
    void TerminalPage::_AboutButtonOnClick(const IInspectable&,
                                           const RoutedEventArgs&)
    {
        _ShowAboutDialog();

        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "NewTabMenuItemClicked",
            TraceLoggingDescription("Event emitted when an item from the new tab menu is invoked"),
            TraceLoggingUInt32(NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
            TraceLoggingValue("About", "ItemType", "The type of item that was clicked in the new tab menu"),
            TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
            TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
    }
    static Json::Value _ReadProgramStatus(const TermControl& control);
    // Method Description:
    // - Called when the users pressed keyBindings while CommandPaletteElement is open.
    // - As of GH#8480, this is also bound to the TabRowControl's KeyUp event.
    //   That should only fire when focus is in the tab row, which is hard to
    //   do. Notably, that's possible:
    //   - When you have enough tabs to make the little scroll arrows appear,
    //     click one, then hit tab
    //   - When Narrator is in Scan mode (which is the a11y bug we're fixing here)
    // - This method is effectively an extract of TermControl::_KeyHandler and TermControl::_TryHandleKeyBinding.
    // Arguments:
    // - e: the KeyRoutedEventArgs containing info about the keystroke.
    // Return Value:
    // - <none>
    void TerminalPage::_KeyDownHandler(const Windows::Foundation::IInspectable& /*sender*/, const Windows::UI::Xaml::Input::KeyRoutedEventArgs& e)
    {
        _DispatchKeyEvent(e, KeyDispatchScope::All);
    }

    void TerminalPage::_SidebarNavigationKeyDown(const Windows::Foundation::IInspectable& /*sender*/, const Windows::UI::Xaml::Input::KeyRoutedEventArgs& e)
    {
        _DispatchKeyEvent(e, KeyDispatchScope::SidebarNavigation);
    }

    bool TerminalPage::_IsSidebarElement(const IInspectable& element) const
    {
        if (!_isVerticalLayout || !_isVerticalRailVisible)
        {
            return false;
        }
        for (auto current = element.try_as<DependencyObject>(); current; current = Media::VisualTreeHelper::GetParent(current))
        {
            if (current == _tabStrip || current == _tabRow)
            {
                return true;
            }
        }
        return false;
    }

    void TerminalPage::_DispatchKeyEvent(const Windows::UI::Xaml::Input::KeyRoutedEventArgs& e, const KeyDispatchScope scope)
    {
        const auto keyStatus = e.KeyStatus();
        const auto vkey = gsl::narrow_cast<WORD>(e.OriginalKey());
        const auto scanCode = gsl::narrow_cast<WORD>(keyStatus.ScanCode);
        const auto modifiers = _GetPressedModifierKeys();

        // GH#11076:
        // For some weird reason we sometimes receive a WM_KEYDOWN
        // message without vkey or scanCode if a user drags a tab.
        // The KeyChord constructor has a debug assertion ensuring that all KeyChord
        // either have a valid vkey/scanCode. This is important, because this prevents
        // accidental insertion of invalid KeyChords into classes like ActionMap.
        if (!vkey && !scanCode)
        {
            return;
        }

        // Alt-Numpad# input will send us a character once the user releases
        // Alt, so we should be ignoring the individual keydowns. The character
        // will be sent through the TSFInputControl. See GH#1401 for more
        // details
        if (modifiers.IsAltPressed() && (vkey >= VK_NUMPAD0 && vkey <= VK_NUMPAD9))
        {
            return;
        }

        // GH#2235: Terminal::Settings hasn't been modified to differentiate
        // between AltGr and Ctrl+Alt yet.
        // -> Don't check for key bindings if this is an AltGr key combination.
        if (modifiers.IsAltGrPressed())
        {
            return;
        }

        const auto actionMap = _settings.ActionMap();
        if (!actionMap)
        {
            return;
        }

        const KeyChord chord{
            modifiers.IsCtrlPressed(),
            modifiers.IsAltPressed(),
            modifiers.IsShiftPressed(),
            modifiers.IsWinPressed(),
            vkey,
            scanCode,
        };
        const auto cmd = actionMap.GetActionByKeyChord(chord);
        if (!cmd)
        {
            return;
        }

        const auto action = cmd.ActionAndArgs();
        const auto sidebarNavigation = action.Action() == ShortcutAction::NextSidebarTab ||
                                       action.Action() == ShortcutAction::PrevSidebarTab;
        const auto sidebarFilter = false;
        // TabRow forwards KeyUp for legacy commands; navigation already ran on PreviewKeyDown.
        if ((scope == KeyDispatchScope::SidebarNavigation && !sidebarNavigation) ||
            (scope == KeyDispatchScope::SidebarFilters && !sidebarFilter) ||
            ((sidebarNavigation || scope == KeyDispatchScope::SidebarFilters) && keyStatus.IsKeyReleased))
        {
            return;
        }
        const auto handled = (action.Action() == ShortcutAction::ToggleSidebar ||
                              action.Action() == ShortcutAction::SwitchToTab ||
                              action.Action() == ShortcutAction::TabSearch || sidebarFilter) ?
                                 _actionDispatch->DoAction(chord, action) :
                                 _actionDispatch->DoAction(action);
        if (!handled)
        {
            return;
        }

        if (_commandPaletteIs(Visibility::Visible) &&
            action.Action() != ShortcutAction::ToggleCommandPalette &&
            action.Action() != ShortcutAction::TabSearch)
        {
            CommandPaletteElement().Visibility(Visibility::Collapsed);
        }
        if (_suggestionsControlIs(Visibility::Visible) &&
            action.Action() != ShortcutAction::ToggleCommandPalette)
        {
            SuggestionsElement().Visibility(Visibility::Collapsed);
        }

        // Let's assume the user has bound the dead key "^" to a sendInput command that sends "b".
        // If the user presses the two keys "^a" it'll produce "bâ", despite us marking the key event as handled.
        // The following is used to manually "consume" such dead keys and clear them from the keyboard state.
        _ClearKeyboardState(vkey, scanCode);
        e.Handled(true);
    }

    bool TerminalPage::OnDirectKeyEvent(const uint32_t vkey, const uint8_t scanCode, const bool down)
    {
        const auto modifiers = _GetPressedModifierKeys();
        if (vkey == VK_SPACE && modifiers.IsAltPressed() && down)
        {
            if (const auto actionMap = _settings.ActionMap())
            {
                const KeyChord chord{
                    modifiers.IsCtrlPressed(),
                    modifiers.IsAltPressed(),
                    modifiers.IsShiftPressed(),
                    modifiers.IsWinPressed(),
                    gsl::narrow_cast<int32_t>(vkey),
                    scanCode,
                };
                if (const auto cmd = actionMap.GetActionByKeyChord(chord))
                {
                    const auto action = cmd.ActionAndArgs();
                    return (action.Action() == ShortcutAction::ToggleSidebar ||
                            action.Action() == ShortcutAction::SwitchToTab ||
                            action.Action() == ShortcutAction::TabSearch) ?
                               _actionDispatch->DoAction(chord, action) :
                               _actionDispatch->DoAction(action);
                }
            }
        }
        return false;
    }

    // Method Description:
    // - Get the modifier keys that are currently pressed. This can be used to
    //   find out which modifiers (ctrl, alt, shift) are pressed in events that
    //   don't necessarily include that state.
    // - This is a copy of TermControl::_GetPressedModifierKeys.
    // Return Value:
    // - The Microsoft::Terminal::Core::ControlKeyStates representing the modifier key states.
    ControlKeyStates TerminalPage::_GetPressedModifierKeys() noexcept
    {
        const auto window = CoreWindow::GetForCurrentThread();
        // DONT USE
        //      != CoreVirtualKeyStates::None
        // OR
        //      == CoreVirtualKeyStates::Down
        // Sometimes with the key down, the state is Down | Locked.
        // Sometimes with the key up, the state is Locked.
        // IsFlagSet(Down) is the only correct solution.

        struct KeyModifier
        {
            VirtualKey vkey;
            ControlKeyStates flags;
        };

        constexpr std::array<KeyModifier, 7> modifiers{ {
            { VirtualKey::RightMenu, ControlKeyStates::RightAltPressed },
            { VirtualKey::LeftMenu, ControlKeyStates::LeftAltPressed },
            { VirtualKey::RightControl, ControlKeyStates::RightCtrlPressed },
            { VirtualKey::LeftControl, ControlKeyStates::LeftCtrlPressed },
            { VirtualKey::Shift, ControlKeyStates::ShiftPressed },
            { VirtualKey::RightWindows, ControlKeyStates::RightWinPressed },
            { VirtualKey::LeftWindows, ControlKeyStates::LeftWinPressed },
        } };

        ControlKeyStates flags;

        for (const auto& mod : modifiers)
        {
            const auto state = window.GetKeyState(mod.vkey);
            const auto isDown = WI_IsFlagSet(state, CoreVirtualKeyStates::Down);

            if (isDown)
            {
                flags |= mod.flags;
            }
        }

        return flags;
    }

    // Method Description:
    // - Discards currently pressed dead keys.
    // - This is a copy of TermControl::_ClearKeyboardState.
    // Arguments:
    // - vkey: The vkey of the key pressed.
    // - scanCode: The scan code of the key pressed.
    void TerminalPage::_ClearKeyboardState(const WORD vkey, const WORD scanCode) noexcept
    {
        std::array<BYTE, 256> keyState;
        if (!GetKeyboardState(keyState.data()))
        {
            return;
        }

        // As described in "Sometimes you *want* to interfere with the keyboard's state buffer":
        //   http://archives.miloush.net/michkap/archive/2006/09/10/748775.html
        // > "The key here is to keep trying to pass stuff to ToUnicode until -1 is not returned."
        std::array<wchar_t, 16> buffer;
        while (ToUnicodeEx(vkey, scanCode, keyState.data(), buffer.data(), gsl::narrow_cast<int>(buffer.size()), 0b1, nullptr) < 0)
        {
        }
    }

    // Method Description:
    // - Configure the AppKeyBindings to use our ShortcutActionDispatch and the updated ActionMap
    //    as the object to handle dispatching ShortcutAction events.
    // Arguments:
    // - bindings: An IActionMapView object to wire up with our event handlers
    void TerminalPage::_HookupKeyBindings(const IActionMapView& actionMap) noexcept
    {
        _bindings->SetDispatch(*_actionDispatch);
        _bindings->SetActionMap(actionMap);
    }

    // Method Description:
    // - Register our event handlers with our ShortcutActionDispatch. The
    //   ShortcutActionDispatch is responsible for raising the appropriate
    //   events for an ActionAndArgs. WE'll handle each possible event in our
    //   own way.
    // Arguments:
    // - <none>
    void TerminalPage::_RegisterActionCallbacks()
    {
        // Hook up the ShortcutActionDispatch object's events to our handlers.
        // They should all be hooked up here, regardless of whether or not
        // there's an actual keychord for them.
#define ON_ALL_ACTIONS(action) HOOKUP_ACTION(action);
        ALL_SHORTCUT_ACTIONS
        INTERNAL_SHORTCUT_ACTIONS
#undef ON_ALL_ACTIONS
    }

    // Method Description:
    // - Get the title of the currently focused terminal control. If this tab is
    //   the focused tab, then also bubble this title to any listeners of our
    //   TitleChanged event.
    // Arguments:
    // - tab: the Tab to update the title for.
    void TerminalPage::_UpdateTitle(const Tab& tab)
    {
        if (tab == _GetFocusedTab())
        {
            TitleChanged.raise(*this, nullptr);

            // agentrail Task 4: keep the vertical titlebar chrome readout in
            // sync with the focused tab's title (shell integration drives it).
            if (const auto tabRowImpl = winrt::get_self<implementation::TabRowControl>(_tabRow))
            {
                tabRowImpl->SetActiveTabTitle(tab.Title());
            }
        }
    }

    // Method Description:
    // - Connects event handlers to the TermControl for events that we want to
    //   handle. This includes:
    //    * the Copy and Paste events, for setting and retrieving clipboard data
    //      on the right thread
    // Arguments:
    // - term: The newly created TermControl to connect the events for
    static std::string _FormatRichTabSessionId(const winrt::guid& sessionId)
    {
        wchar_t buffer[40]{};
        StringFromGUID2(sessionId, buffer, ARRAYSIZE(buffer));
        std::wstring value{ buffer };
        if (value.size() > 2 && value.front() == L'{' && value.back() == L'}')
        {
            value = value.substr(1, value.size() - 2);
        }
        return winrt::to_string(winrt::hstring{ value });
    }

    std::string TerminalPage::_FindSessionIdForControl(const TermControl& control)
    {
        if (const auto conn = control.Connection())
        {
            const auto sid = conn.SessionId();
            if (sid != winrt::guid{})
            {
                return _FormatRichTabSessionId(sid);
            }
        }
        return {};
    }

    void TerminalPage::_AttachOrUpdateRichTabControl(const TermControl& control)
    {
        if constexpr (!Feature_RichTabProviders::IsEnabled())
        {
            return;
        }
        if (!control)
        {
            return;
        }
        if (control.ConnectionState() != ConnectionState::Connected)
        {
            return;
        }

        const auto sessionId = _FindSessionIdForControl(control);
        if (sessionId.empty())
        {
            return;
        }

        const auto key = reinterpret_cast<uintptr_t>(winrt::get_abi(control));
        const auto workingDirectory = std::filesystem::path{ control.WorkingDirectory().c_str() };
        const auto authoritative = control.WorkingDirectoryReportedByShell();
        const auto shellName = control.ShellName();
        std::optional<std::string> shellType;
        if (!shellName.empty())
        {
            shellType = winrt::to_string(shellName);
        }

        auto& broker = ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::Instance();
        std::optional<::Microsoft::Terminal::RichTab::Provider::ProviderBroker::AttachmentId> existing;
        std::optional<::Microsoft::Terminal::RichTab::Provider::ProviderBroker::AttachmentId> staleAttachment;
        uint64_t reservation = 0;
        {
            std::lock_guard lock{ _richTabAttachmentsMutex };
            if (const auto found = _richTabAttachments.find(key); found != _richTabAttachments.end())
            {
                if (found->second.sessionId == sessionId)
                {
                    existing = found->second.id;
                }
                else
                {
                    staleAttachment = found->second.id;
                    const auto staleSessionId = found->second.sessionId;
                    _richTabAttachments.erase(found);
                    const auto sessionStillAttached = std::ranges::any_of(
                        _richTabAttachments,
                        [&](const auto& pair) {
                            return pair.second.sessionId == staleSessionId;
                        });
                    if (!sessionStillAttached)
                    {
                        _richTabPresentations.erase(staleSessionId);
                    }
                }
            }
            reservation = _nextRichTabAttachmentReservation++;
        }
        if (staleAttachment)
        {
            broker.Detach(*staleAttachment);
        }

        if (existing)
        {
            broker.UpdateContext(*existing, workingDirectory, authoritative, shellType);
            if (_RichTabCwdDependentFieldsVisible())
            {
                _UpdateRichTabFirstPartyFields(control);
            }
            return;
        }

        auto firstPartyFields = _BuildRichTabFirstPartyFields(control);
        ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::VisibleFieldMap visibleFields;
        visibleFields.emplace("com.microsoft.intelligent-terminal.git-status",
                              std::unordered_set<std::string>{ _richTabVisibleFields.begin(), _richTabVisibleFields.end() });
        const auto attachment = broker.Attach(
            {
                sessionId,
                workingDirectory,
                authoritative,
                shellType,
                std::move(firstPartyFields),
            },
            [weakThis = get_weak(), key, reservation](const auto& update) {
                if (const auto page = weakThis.get())
                {
                    page->Dispatcher().RunAsync(
                        winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                        [weakThis, key, reservation, update]() {
                            if (const auto page = weakThis.get())
                            {
                                page->_ApplyRichTabUpdate(key, reservation, update);
                            }
                        });
                }
            },
            std::move(visibleFields));
        if (attachment != 0)
        {
            std::lock_guard lock{ _richTabAttachmentsMutex };
            _richTabAttachments.insert_or_assign(
                key,
                RichTabAttachment{ attachment, sessionId, reservation });
        }
        if (attachment != 0 && _RichTabCwdDependentFieldsVisible())
        {
            _UpdateRichTabFirstPartyFields(control);
        }
    }

    void TerminalPage::_DetachRichTabControl(const TermControl& control)
    {
        if constexpr (!Feature_RichTabProviders::IsEnabled())
        {
            return;
        }
        if (!control)
        {
            return;
        }

        const auto key = reinterpret_cast<uintptr_t>(winrt::get_abi(control));
        std::optional<RichTabAttachment> attachment;
        {
            std::lock_guard lock{ _richTabAttachmentsMutex };
            if (const auto found = _richTabAttachments.find(key); found != _richTabAttachments.end())
            {
                attachment = std::move(found->second);
                _richTabAttachments.erase(found);
                const auto sessionStillAttached = std::ranges::any_of(
                    _richTabAttachments,
                    [&](const auto& pair) {
                        return pair.second.sessionId == attachment->sessionId;
                    });
                if (!sessionStillAttached)
                {
                    _richTabPresentations.erase(attachment->sessionId);
                }
            }
        }
        if (attachment)
        {
            ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::Instance().Detach(attachment->id);
        }
    }

    void TerminalPage::_NotifyRichTabControl(
        const TermControl& control,
        const ::Microsoft::Terminal::RichTab::Provider::ActivationEvent reason)
    {
        if constexpr (!Feature_RichTabProviders::IsEnabled())
        {
            return;
        }
        if (!control)
        {
            return;
        }

        const auto key = reinterpret_cast<uintptr_t>(winrt::get_abi(control));
        ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::AttachmentId attachment{ 0 };
        {
            std::lock_guard lock{ _richTabAttachmentsMutex };
            if (const auto found = _richTabAttachments.find(key); found != _richTabAttachments.end())
            {
                attachment = found->second.id;
            }
        }
        if (attachment != 0)
        {
            ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::Instance().Notify(attachment, reason);
        }
    }

    void TerminalPage::_ReleaseRichTabAttachments(const std::shared_ptr<Pane>& rootPane)
    {
        if (!rootPane)
        {
            return;
        }
        rootPane->WalkTree([&](const auto& pane) {
            if (const auto control = pane->GetTerminalControl())
            {
                _DetachRichTabControl(control);
            }
            return false;
        });
    }

    static Json::Value _ReadProgramStatus(const TermControl& control)
    {
        const auto encoded = winrt::to_string(control.ProgramStatusJson());
        Json::Value snapshot;
        Json::CharReaderBuilder builder;
        std::string errors;
        const std::unique_ptr<Json::CharReader> reader{ builder.newCharReader() };
        if (!reader->parse(encoded.data(), encoded.data() + encoded.size(), &snapshot, &errors) || !snapshot.isObject())
        {
            LOG_HR_MSG(E_UNEXPECTED, "Invalid terminal program status snapshot");
            return {};
        }
        return snapshot;
    }

    static winrt::hstring _ProgramStatusLabel(const ::Microsoft::Terminal::ProgramStatusPresentation::Category category)
    {
        using Category = ::Microsoft::Terminal::ProgramStatusPresentation::Category;
        switch (category)
        {
        case Category::InputRequest:
        case Category::Blocked:
        case Category::Attention:
            return RS_(L"VerticalTabsHistoryStatusAttention");
        case Category::Error:
            return RS_(L"VerticalTabsHistoryStatusError");
        case Category::Working:
            return RS_(L"VerticalTabsHistoryStatusWorking");
        case Category::Done:
            return RS_(L"ProgramStatusCompleted");
        case Category::Idle:
            return RS_(L"VerticalTabsHistoryStatusIdle");
        default:
            return {};
        }
    }

    static void _ProgramTaskDescription(::Microsoft::Terminal::ProgramStatusPresentation::PaneStatus& status, const Json::Value& snapshot)
    {
        status.taskState = snapshot.get("state", "").isString() ? snapshot["state"].asString() : std::string{};
        status.blockKind = snapshot.get("kind", "").isString() ? snapshot["kind"].asString() : std::string{};
        status.title = snapshot["title"].isString() ? std::wstring{ winrt::to_hstring(snapshot["title"].asString()) } : std::wstring{};
        status.message = snapshot["message"].isString() ? std::wstring{ winrt::to_hstring(snapshot["message"].asString()) } : std::wstring{};
    }

    ::Microsoft::Terminal::ProgramStatusPresentation::PaneStatus TerminalPage::_ProgramPaneStatus(const Json::Value& snapshot, const TermControl& control)
    {
        ::Microsoft::Terminal::ProgramStatusPresentation::PaneStatus result;
        result.observed = snapshot.get("observed", false).asBool();
        result.nativeLeaseActive = snapshot.get("native_lease_active", result.observed).asBool();
        result.working = snapshot.get("working", 0).asUInt();
        result.blocked = snapshot.get("blocked", 0).asUInt();
        result.error = snapshot.get("error", 0).asUInt();
        result.unseenDone = snapshot.get("unseen_done", 0).asUInt();
        result.unseenError = snapshot.get("unseen_error", 0).asUInt();
        _ProgramTaskDescription(result, snapshot);
        if (const auto connection = control.Connection())
        {
            result.connectionError = connection.State() == ConnectionState::Failed;
        }
        if (snapshot["progress"].isUInt() && snapshot["progress"].asUInt() <= 100)
        {
            result.progress = snapshot["progress"].asUInt();
        }
        return result;
    }

    std::optional<::Microsoft::Terminal::ProgramStatusPresentation::PaneStatus> TerminalPage::_ParseHistoryProgramStatus(const Json::Value& pane)
    {
        const auto& program = pane["program_status"];
        const auto counts = { "working", "blocked", "unseen_done", "unseen_error" };
        const auto strings = { "state", "kind", "title", "message", "task_id" };
        if (!program.isObject() || !program["observed"].isBool() ||
            (!program["native_lease_active"].isNull() && !program["native_lease_active"].isBool()) ||
            (!program["error"].isNull() && (!program["error"].isUInt() || program["error"].asUInt() > 256)) ||
            std::ranges::any_of(counts, [&](const auto key) { return !program[key].isUInt() || program[key].asUInt() > 256; }) ||
            std::ranges::any_of(strings, [&](const auto key) { return !program[key].isNull() && !program[key].isString(); }) ||
            (!program["progress"].isNull() && (!program["progress"].isUInt() || program["progress"].asUInt() > 100)))
        {
            LOG_HR_MSG(E_INVALIDARG, "WTA history program status has an invalid facet");
            return std::nullopt;
        }
        if (!program["observed"].asBool())
        {
            return std::nullopt;
        }
        auto result = ::Microsoft::Terminal::ProgramStatusPresentation::PaneStatus{
            true,
            program.get("native_lease_active", program["observed"]).asBool(),
            program["working"].asUInt(),
            program["blocked"].asUInt(),
            program["unseen_done"].asUInt(),
            program["unseen_error"].asUInt(),
            false,
            false,
            false,
            program["progress"].isUInt() ? std::optional<uint32_t>{ program["progress"].asUInt() } : std::nullopt,
            false,
        };
        result.error = program.get("error", 0).asUInt();
        _ProgramTaskDescription(result, program);
        return result;
    }

    winrt::hstring TerminalPage::_ProgramSummaryText(const ::Microsoft::Terminal::ProgramStatusPresentation::Summary& summary)
    {
        using Category = ::Microsoft::Terminal::ProgramStatusPresentation::Category;
        if (summary.category == Category::None)
        {
            return {};
        }
        auto text = std::wstring{ _ProgramStatusLabel(summary.category) };
        if (summary.category == Category::Blocked && summary.blockKind == "permission")
        {
            text = RS_(L"ProgramStatusPermissionRequested");
        }
        else if (summary.category == Category::Blocked && summary.blockKind == "auth")
        {
            text = RS_(L"ProgramStatusWaitingAuthentication");
        }
        return winrt::hstring{ ::Microsoft::Terminal::ProgramStatusPresentation::FormatText(
            summary, text, summary.progress ? _FormatLocalizedPercentValue(*summary.progress) : winrt::hstring{}) };
    }

    enum class ProgramStatusDetailsSurface
    {
        TabHover,
        PaneList,
    };

    static winrt::hstring _ProgramStatusDetails(const Json::Value& snapshot,
                                                const ::Microsoft::Terminal::ProgramStatusPresentation::PaneStatus& status,
                                                const ProgramStatusDetailsSurface surface,
                                                const ::Microsoft::Terminal::ProgramStatusPresentation::Summary* hover = nullptr)
    {
        using namespace ::Microsoft::Terminal::ProgramStatusPresentation;
        const auto showSourceLabels = surface == ProgramStatusDetailsSurface::PaneList;
        std::wstring details;
        if (showSourceLabels && (status.canonicalInput || status.canonicalWorking))
        {
            details.append(L"Hook/ACP: ");
            details.append(_ProgramStatusLabel(status.canonicalInput ? Category::InputRequest : Category::Working));
            if (status.canonicalInput && !status.inputMessage.empty())
            {
                details.append(L" | \u2068");
                details.append(::Microsoft::Terminal::ProgramStatusPresentation::DisplayText(status.inputMessage));
                details.append(L"\u2069");
            }
        }
        if (showSourceLabels)
        {
            if (!details.empty())
            {
                details.append(L"\n");
            }
            details.append(L"OSC 7501:");
        }
        else if (status.canonicalInput && !status.inputMessage.empty() && (!hover || hover->source != DescriptionSource::InputMessage))
        {
            details.append(L"\u2068");
            details.append(::Microsoft::Terminal::ProgramStatusPresentation::DisplayText(status.inputMessage));
            details.append(L"\u2069");
        }
        for (const bool archived : { false, true })
        {
            for (const auto& record : snapshot[archived ? "results" : "records"])
            {
                if (archived &&
                    (!record.get("unread", false).asBool() ||
                     std::any_of(snapshot["records"].begin(), snapshot["records"].end(), [&](const auto& current) {
                         return current["id"] == record["id"] && current["state"] == record["state"];
                     })))
                {
                    continue;
                }
                const auto state = record["state"].asString();
                const auto showResult = state == "done" || state == "error";
                if (!showSourceLabels &&
                    ((showResult && !record.get("unread", false).asBool()) ||
                     (!showResult && record["title"].asString().empty() && record["message"].asString().empty())))
                {
                    continue;
                }
                const auto category = state == "working" ? Category::Working :
                                      state == "blocked" ? Category::Blocked :
                                      state == "done"    ? Category::Done :
                                      state == "error"   ? Category::Error :
                                                           Category::Idle;
                // The vertical summary and records come from the same single-pane snapshot.
                const auto selected = hover && hover->representsTask && !archived && record["id"] == snapshot["task_id"];
                const auto omitMessage = selected && hover->source == DescriptionSource::Message;
                const auto omitTitle = (selected && hover->source == DescriptionSource::Title) ||
                                       (hover && !record["message"].asString().empty() &&
                                        SameDisplayText(winrt::to_hstring(record["title"].asString()), winrt::to_hstring(record["message"].asString())));
                auto hasText = showSourceLabels || (showResult && !selected);
                if (!hasText && (omitTitle || record["title"].asString().empty()) && (omitMessage || record["message"].asString().empty()))
                {
                    continue;
                }
                if (!details.empty())
                {
                    details.append(L"\n");
                }
                if (showSourceLabels)
                {
                    details.append(L"/");
                    details.append(winrt::to_hstring(record.get("id", "").asString()));
                    details.append(L": ");
                }
                if (archived)
                {
                    details.append(RS_(L"ProgramStatusPreviousResult"));
                    details.append(L" - ");
                }
                if (hasText)
                {
                    details.append(_ProgramStatusLabel(category));
                }
                if (showSourceLabels && record["progress"].isUInt())
                {
                    details.append(fmt::format(FMT_COMPILE(L" {}%"), record["progress"].asUInt()));
                }
                for (const auto* field : { "app", "title", "kind", "message" })
                {
                    const std::string_view name{ field };
                    if ((!showSourceLabels && (name == "app" || name == "kind")) ||
                        (omitTitle && name == "title") || (omitMessage && name == "message"))
                    {
                        continue;
                    }
                    if (record[field].isString() && !record[field].asString().empty())
                    {
                        const auto value = winrt::to_hstring(record[field].asString());
                        details.append(hasText ? L" | \u2068" : L"\u2068");
                        details.append(::Microsoft::Terminal::ProgramStatusPresentation::DisplayText(std::wstring_view{ value.c_str(), value.size() }));
                        details.append(L"\u2069");
                        hasText = true;
                    }
                }
                if (details.size() > 16384)
                {
                    return winrt::hstring{ details };
                }
            }
        }
        return winrt::hstring{ details };
    }

    void TerminalPage::_UpdateProgramStatusForTab(Tab& tab)
    {
        if constexpr (!Feature_ProgramStatusProtocol::IsEnabled())
        {
            return;
        }
        using namespace ::Microsoft::Terminal::ProgramStatusPresentation;
        std::vector<PaneStatus> panes;
        std::vector<std::pair<uint32_t, TermControl>> controls;
        auto visible = tab.GetVisiblePaneSnapshot();
        std::vector<PaneStatus> splitStatuses;
        std::optional<Tab::VerticalProgramHover> hover;
        std::wstring details;
        if (const auto root = tab.GetRootPane())
        {
            root->WalkTree([&](const auto& pane) {
                if (const auto control = pane->GetTerminalControl())
                {
                    const auto snapshot = _ReadProgramStatus(control);
                    auto status = _ProgramPaneStatus(snapshot, control);
                    const auto contentId = pane->ContentId().value();
                    if (visible.size() == 1 && visible.front().ContentId == contentId)
                    {
                        const auto single = Reduce(std::span{ &status, 1 });
                        if (single.category != Category::None)
                        {
                            hover.emplace();
                            hover->summary = _ProgramSummaryText(single);
                            hover->paneTitle = control.Title();
                            hover->details = _ProgramStatusDetails(snapshot, status, ProgramStatusDetailsSurface::TabHover, &single);
                        }
                    }
                    else if (visible.size() > 1 && std::ranges::find(visible, contentId, &Tab::VisiblePaneSnapshot::ContentId) != visible.end())
                    {
                        splitStatuses.push_back(status);
                    }
                    panes.push_back(status);
                    controls.emplace_back(contentId, control);
                    if (status.observed && details.size() < 32768)
                    {
                        const auto paneDetails = _ProgramStatusDetails(snapshot, status, ProgramStatusDetailsSurface::TabHover);
                        if (!paneDetails.empty())
                        {
                            if (!details.empty())
                            {
                                details.append(L"\n\n");
                            }
                            const auto title = control.Title();
                            if (std::wstring_view{ title }.find_first_not_of(L" \t\r\n") != std::wstring_view::npos)
                            {
                                details.append(title);
                                details.append(L"\n");
                            }
                            details.append(paneDetails);
                        }
                    }
                }
                return false;
            });
        }
        const auto summary = std::any_of(panes.begin(), panes.end(), [](const auto& pane) { return pane.observed; }) ? Reduce(panes) : Summary{};
        if (visible.size() > 1)
        {
            hover.emplace().summary = winrt::hstring{ FormatPaneCounts(splitStatuses, _ProgramStatusLabel) };
        }
        else if (!hover && summary.category != Category::None)
        {
            // A hidden or auxiliary pane may still contribute to the permanent header.
            hover.emplace();
        }
        auto text = _ProgramSummaryText(summary);
        std::vector<Pane::TaskbarStateWithContentId> states;
        for (size_t i = 0; i < panes.size(); ++i)
        {
            const auto& pane = panes[i];
            const auto canonicalOverlay = pane.canonicalInput || pane.canonicalAttention || pane.connectionError || pane.canonicalWorking;
            // WTA's qualified ownership can outlast the local native lease.
            const auto& [contentId, control] = controls[i];
            if (!pane.SuppressesLegacyBadge() && !pane.nativeLeaseActive && !canonicalOverlay)
            {
                continue;
            }
            const auto category = Reduce(std::span{ &pane, 1 }).category;
            const auto state = category == Category::InputRequest || category == Category::Blocked ? 4u :
                               category == Category::Error                                         ? 2u :
                               category == Category::Attention                                     ? 4u :
                               category == Category::Working                                       ? (summary.progress ? 1u : 3u) :
                                                                                                     0u;
            states.push_back({
                .CombinedState = winrt::make<implementation::TaskbarState>(state, summary.progress.value_or(0)),
                .ContentId = contentId,
                // Synthesized error/paused states are meaningful to the taskbar, but have no progress to draw in the header.
                .StatusOnly = state == 2 || state == 4,
            });
        }
    }

    bool TerminalPage::_RichTabCwdDependentFieldsVisible() const
    {
        return _tabStrip.RichTabWorkingDirectoryVisible() ||
               _tabStrip.RichTabRepositoryVisible() ||
               _tabStrip.RichTabBranchVisible() ||
               _tabStrip.RichTabChangesVisible();
    }

    std::vector<std::string> TerminalPage::_SelectedRichTabVisibleFields() const
    {
        std::vector<std::string> fields;
        for (const auto& [visible, name] : {
                 std::pair{ _tabStrip.RichTabWorkingDirectoryVisible(), "workingDirectory" },
                 std::pair{ _tabStrip.RichTabRepositoryVisible(), "repository" },
                 std::pair{ _tabStrip.RichTabBranchVisible(), "branch" },
                 std::pair{ _tabStrip.RichTabChangesVisible(), "changes" } })
        {
            if (visible)
            {
                fields.emplace_back(name);
            }
        }
        return fields;
    }

    std::unordered_map<std::string, std::string> TerminalPage::_BuildRichTabFirstPartyFields(const TermControl& control)
    {
        (void)control;
        std::unordered_map<std::string, std::string> firstPartyFields;
        firstPartyFields.emplace("branchLabel", winrt::to_string(RS_(L"VerticalTabsMetadataBranch/Text")));
        firstPartyFields.emplace("changesLabel", winrt::to_string(RS_(L"VerticalTabsMetadataChanges/Text")));
        return firstPartyFields;
    }

    void TerminalPage::_UpdateRichTabFirstPartyFields(const TermControl& control)
    {
        const auto key = reinterpret_cast<uintptr_t>(winrt::get_abi(control));
        ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::AttachmentId attachment{ 0 };
        {
            std::lock_guard lock{ _richTabAttachmentsMutex };
            if (const auto found = _richTabAttachments.find(key); found != _richTabAttachments.end())
            {
                attachment = found->second.id;
            }
        }
        if (attachment == 0)
        {
            return;
        }
        ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::Instance().UpdateFirstPartyFields(
            attachment,
            _BuildRichTabFirstPartyFields(control));
        if (_RichTabCwdDependentFieldsVisible())
        {
        }
    }

    void TerminalPage::_RefreshRichTabForTab(Tab& tab, const bool activate, const bool refreshPaneItems)
    {
        _UpdateProgramStatusForTab(tab);
        if constexpr (!Feature_RichTabProviders::IsEnabled())
        {
            tab.SetRichTabPresentation(std::nullopt);
            return;
        }

        // The auxiliary assistant is not a sidebar pane; its focus must not replace terminal metadata.
        const auto activePane = tab.GetActivePane();
        const auto control = activePane ? activePane->GetTerminalControl() : nullptr;
        if (!control)
        {
            tab.SetRichTabPresentation(std::nullopt);
            return;
        }

        _AttachOrUpdateRichTabControl(control);
        _UpdateRichTabFirstPartyFields(control);
        const auto key = reinterpret_cast<uintptr_t>(winrt::get_abi(control));
        ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::AttachmentId attachment{ 0 };
        {
            std::lock_guard lock{ _richTabAttachmentsMutex };
            if (const auto found = _richTabAttachments.find(key); found != _richTabAttachments.end())
            {
                attachment = found->second.id;
            }
        }
        const auto sessionId = _FindSessionIdForControl(control);
        if (const auto presentation = _richTabPresentations.find(sessionId);
            presentation != _richTabPresentations.end())
        {
            tab.SetRichTabPresentation(presentation->second.presentation);
        }
        else
        {
            tab.SetRichTabPresentation(std::nullopt);
        }

        if (refreshPaneItems)
        {
            if (const auto projectedTab = _GetTabByTabViewItem(tab.TabViewItem());
                projectedTab)
            {
                _RefreshTabStripPaneItems(_GetTabImpl(projectedTab));
            }
        }

        if (activate)
        {
            if (attachment != 0)
            {
                ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::Instance().Activate(attachment);
            }
        }
    }

    void TerminalPage::_ApplyRichTabUpdate(
        const uintptr_t controlKey,
        const uint64_t reservation,
        const ::Microsoft::Terminal::RichTab::Provider::BrokerUpdate& update)
    {
        auto& broker = ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::Instance();
        ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::AttachmentId attachmentId{ 0 };
        bool matchesAttachment = false;
        {
            std::lock_guard lock{ _richTabAttachmentsMutex };
            const auto attachment = _richTabAttachments.find(controlKey);
            if (attachment != _richTabAttachments.end())
            {
                attachmentId = attachment->second.id;
                matchesAttachment = attachment->second.reservation == reservation &&
                                    attachment->second.sessionId == update.sessionId;
            }
        }
        if (!matchesAttachment)
        {
            broker.TraceCwd(update.sessionId, attachmentId, ::Microsoft::Terminal::RichTab::Provider::CwdDiagnosticStage::UiResult, ::Microsoft::Terminal::RichTab::Provider::CwdDiagnosticOutcome::Unmatched, std::nullopt, update.updateSequence, update.diagnosticCwdToken, update.contextRevision);
            return;
        }

        auto& state = _richTabPresentations[update.sessionId];
        if (state.sessionIncarnation > update.sessionIncarnation ||
            (state.sessionIncarnation == update.sessionIncarnation &&
             state.updateSequence >= update.updateSequence))
        {
            broker.TraceCwd(update.sessionId, attachmentId, ::Microsoft::Terminal::RichTab::Provider::CwdDiagnosticStage::UiResult, ::Microsoft::Terminal::RichTab::Provider::CwdDiagnosticOutcome::Stale, std::nullopt, update.updateSequence, update.diagnosticCwdToken, update.contextRevision);
            return;
        }
        state = RichTabPresentationState{
            update.sessionIncarnation,
            update.updateSequence,
            update.presentation,
        };

        const auto target = winrt::guid{ winrt::to_hstring(update.sessionId) };
        bool presented = false;
        for (const auto& projectedTab : _tabs)
        {
            if (const auto tab = _GetTabImpl(projectedTab))
            {
                const auto rootPane = tab->GetRootPane();
                if (!rootPane || !rootPane->FindPaneBySessionId(target))
                {
                    continue;
                }
                const auto activePane = tab->GetActivePane();
                const auto presentedPane = activePane;
                if (presentedPane && presentedPane->GetSessionId() == target)
                {
                    tab->SetRichTabPresentation(update.presentation);
                    presented = true;
                }
                _ApplyTabListProjection(*tab);
                if (!presented && _isVerticalLayout && _tabStrip && !_DeferSidebarUpdates() &&
                    !_rearranging && !_mutatingTabCollections)
                {
                    const auto display = winrt::get_self<implementation::TabStrip>(_tabStrip)->DisplayItemForTab(tab->TabViewItem());
                    if (display && _IsTabVisibleInProjection(tab, display) &&
                        display.ChildrenVisibility() == Visibility::Visible)
                    {
                        const auto expected = update.presentation ? winrt::hstring{ update.presentation->text } : winrt::hstring{};
                        for (const auto& pane : tab->GetVisiblePaneSnapshot())
                        {
                            if (pane.SessionId != target || !_IsPaneRowProjectionEligible(pane))
                            {
                                continue;
                            }
                            for (const auto& item : display.PaneItems())
                            {
                                if (item.ContentId() == pane.ContentId && item.MetadataText() == expected)
                                {
                                    presented = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
        broker.TraceCwd(update.sessionId, attachmentId, ::Microsoft::Terminal::RichTab::Provider::CwdDiagnosticStage::UiResult, presented ? ::Microsoft::Terminal::RichTab::Provider::CwdDiagnosticOutcome::Applied : ::Microsoft::Terminal::RichTab::Provider::CwdDiagnosticOutcome::Unmatched, std::nullopt, update.updateSequence, update.diagnosticCwdToken, update.contextRevision);
    }

    static std::optional<winrt::guid> _TryParsePaneSessionId(const std::string_view value) noexcept
    {
        try
        {
            const auto text = winrt::to_hstring(value);
            return value.starts_with('{') ? ::Microsoft::Console::Utils::GuidFromString(text.c_str()) : ::Microsoft::Console::Utils::GuidFromPlainString(text.c_str());
        }
        catch (...)
        {
            return std::nullopt;
        }
    }
    // Walk every tab's pane tree and return the StableId of the tab that
    // owns the given control. Used to tag protocol events with both pane
    // GUID and tab id so wta can route per-tab regardless of which tab is
    // currently active.
    std::string TerminalPage::_FindTabIdForControl(const TermControl& control)
    {
        if (!control)
        {
            return {};
        }
        for (const auto& tab : _RuntimeTabs())
        {
            const auto tabImpl = _GetTabImpl(tab);
            if (!tabImpl)
            {
                continue;
            }
            const auto rootPane = tabImpl->GetRootPane();
            if (!rootPane)
            {
                continue;
            }
            const auto match = rootPane->WalkTree([&](const auto& p) -> std::shared_ptr<Pane> {
                const auto ctl = p->GetTerminalControl();
                return (ctl && ctl == control) ? p : nullptr;
            });
            if (match)
            {
                return winrt::to_string(tabImpl->StableId());
            }
        }
        return {};
    }

    std::string TerminalPage::_FindTabIdForSessionId(const std::string_view sessionId)
    {
        for (const auto& tab : _RuntimeTabs())
        {
            const auto tabImpl = _GetTabImpl(tab);
            if (!tabImpl)
            {
                continue;
            }
            const auto rootPane = tabImpl->GetRootPane();
            if (!rootPane)
            {
                continue;
            }
            const auto match = rootPane->WalkTree([&](const auto& p) -> std::shared_ptr<Pane> {
                const auto control = p->GetTerminalControl();
                return (control && _FindSessionIdForControl(control) == sessionId) ? p : nullptr;
            });
            if (match)
            {
                return winrt::to_string(tabImpl->StableId());
            }
        }
        return {};
    }

    void TerminalPage::_OnTerminalBackgroundBrushChanged(const TermControl& control)
    {
        (void)control;
        for (const auto& tab : _tabs)
        {
            if (const auto tabImpl = _GetTabImpl(tab))
            {
            }
        }

        _updateThemeColors();
        return;
        try
        {
            Dispatcher().RunAsync(CoreDispatcherPriority::Normal, [weakThis = get_weak()]() {
                if (const auto page = weakThis.get())
                {
                    if (!page->_windowPanesShutdown && !page->_windowCloseAccepted)
                    {
                        try
                        {
                            page->_updateThemeColors();
                        }
                        CATCH_LOG()
                    }
                }
            });
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION();
            if (!_windowPanesShutdown && !_windowCloseAccepted)
            {
                _updateThemeColors();
            }
        }
    }

    void TerminalPage::_RegisterTerminalEvents(TermControl term)
    {
        const auto publication = _receivingContentTransfer ? _receivingContentTransfer->publication : nullptr;
        term.RaiseNotice({ this, &TerminalPage::_ControlNoticeRaisedHandler });

        term.WriteToClipboard({ get_weak(), &TerminalPage::_copyToClipboard });
        term.PasteFromClipboard({ this, &TerminalPage::_PasteFromClipboardHandler });
        term.OpenHyperlink({ this, &TerminalPage::_OpenHyperlinkHandler });

        // Add an event handler for when the terminal or tab wants to set a
        // progress indicator on the taskbar

        term.ConnectionStateChanged({ get_weak(), &TerminalPage::_ConnectionStateChangedHandler });

        term.PropertyChanged([weakThis = get_weak()](auto& sender, auto& e) {
            if (auto page{ weakThis.get() })
            {
                if (e.PropertyName() == L"BackgroundBrush")
                {
                    page->_OnTerminalBackgroundBrushChanged(sender.template as<TermControl>());
                }
            }
        });

        term.ShowWindowChanged({ get_weak(), &TerminalPage::_ShowWindowChangedHandler });
        term.SearchMissingCommand({ get_weak(), &TerminalPage::_SearchMissingCommandHandler });
        term.WindowSizeChanged({ get_weak(), &TerminalPage::_WindowSizeChanged });

        // Forward VT sequences and connection state changes to protocol clients.
        // This is unconditional — if no pipe client is listening, the event raise is a noop.
        //
        // Capture each signal's connection identity before dispatch. Restart
        // replaces the connection while retaining this control.
        //
        // VtSequenceReceived fires on the connection reader thread (background).
        // The dispatched continuation calls `_FindTabIdForSessionId`, which walks
        // `_tabs` and has UI thread affinity, so the event raise has to run on
        // the UI thread. `_FindSessionIdForControl` itself is thread-safe
        // (only reads `Connection().SessionId()`). The tab lookup and protocol
        // event raise remain on the UI thread.
        {
            winrt::weak_ref<TermControl> weakTerm{ term };

            if constexpr (Feature_ProgramStatusProtocol::IsEnabled())
            {
                term.ProgramStatusChanged([weakThis = get_weak(), weakTerm, publication](auto&&, auto&&) {
                    const auto page = weakThis.get();
                    const auto control = weakTerm.get();
                    if (!page || !control || (publication && !publication->load(std::memory_order_acquire)))
                    {
                        return;
                    }
                    const auto sessionId = page->_FindSessionIdForControl(control);
                    page->Dispatcher().RunAsync(
                        winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                        [weakThis, weakTerm, publication, sessionId]() {
                            const auto page = weakThis.get();
                            const auto control = weakTerm.get();
                            if (!page || !control || sessionId.empty() ||
                                (publication && !publication->load(std::memory_order_acquire)) ||
                                page->_FindSessionIdForControl(control) != sessionId)
                            {
                                return;
                            }
                            const auto tabId = page->_FindTabIdForControl(control);
                            winrt::com_ptr<Tab> ownerTab;
                            for (const auto& projected : page->_tabs)
                            {
                                const auto tab = page->_GetTabImpl(projected);
                                if (tab && winrt::to_string(tab->StableId()) == tabId)
                                {
                                    ownerTab = tab;
                                    break;
                                }
                            }
                            if (ownerTab)
                            {
                                page->_UpdateProgramStatusForTab(*ownerTab);
                                page->_ApplyTabListProjection(*ownerTab);
                            }
                            auto snapshot = _ReadProgramStatus(control);
                            if (snapshot.isObject())
                            {
                                snapshot.removeMember("records");
                                snapshot.removeMember("results");
                                snapshot.removeMember("report_revision");
                                snapshot["pane_id"] = sessionId;
                                snapshot["tab_id"] = tabId;
                                page->_RaiseProtocolEvent("program_status_changed", snapshot);
                            }
                        });
                });
            }

            const auto observe = [weakThis = get_weak(), weakTerm, publication](const bool attention, const uint64_t, const bool) {
                if (!attention)
                {
                    return;
                }
                if (const auto page = weakThis.get())
                {
                    const auto control = weakTerm.get();
                    if (!control)
                    {
                        return;
                    }
                    page->Dispatcher().RunAsync(
                        winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                        [weakThis, weakTerm, publication]() {
                            if (publication && !publication->load(std::memory_order_acquire))
                            {
                                return;
                            }
                            if (const auto page = weakThis.get())
                            {
                                if (const auto control = weakTerm.get())
                                {
                                    const auto tabId = page->_FindTabIdForControl(control);
                                    for (const auto& projected : page->_tabs)
                                    {
                                        if (const auto tab = page->_GetTabImpl(projected);
                                            tab && winrt::to_string(tab->StableId()) == tabId)
                                        {
                                            page->_UpdateProgramStatusForTab(*tab);
                                            page->_RefreshTabStripPaneItems(tab);
                                            break;
                                        }
                                    }
                                }
                            }
                        });
                }
            };

            std::shared_ptr<winrt::Microsoft::Terminal::Control::ControlCore::WarningBell_revoker> parsedBell;
            if (const auto content = winrt::get_self<ContentManager>(_manager)->TryLookupCore(term.ContentId()))
            {
                parsedBell = std::make_shared<winrt::Microsoft::Terminal::Control::ControlCore::WarningBell_revoker>(
                content.Core().WarningBell(winrt::auto_revoke, [observe](auto&&, auto&&) { observe(true, 0, false); }));
            }
            else
            {
                LOG_HR_MSG(E_UNEXPECTED, "Native observation source has no terminal core");
            }
            // The control's observation handler owns the raw subscription across stashing,
            // and revokes it when this control is retired rather than retaining it on the core.
            term.SetTaskbarProgress([observe, parsedBell](auto&&, const winrt::Windows::Foundation::IInspectable& args) {
                if (!args)
                {
                    return; // Program Status redraw, not parsed legacy progress.
                }
                const auto value = args.try_as<winrt::Windows::Foundation::IPropertyValue>();
                if (!value || value.Type() != winrt::Windows::Foundation::PropertyType::UInt64Array)
                {
                    LOG_HR_MSG(E_INVALIDARG, "Parsed taskbar observation has no state value");
                    return;
                }
                winrt::com_array<uint64_t> update;
                value.GetUInt64Array(update);
                if (update.size() == 2)
                {
                    observe(false, update[0], update[1] != 0);
                }
            });

            term.VtSequenceReceived(
                [weakThis = get_weak(), weakTerm, publication](auto&&, const winrt::hstring& seq) {
                    if (std::wstring_view{ seq }.starts_with(L"osc:7577;"))
                    {
                        // Already applied synchronously by the content-owned
                        // receiver. Never queue or broadcast private reports.
                        return;
                    }
                    if (publication && !publication->load(std::memory_order_acquire))
                    {
                        return;
                    }
                    auto strongThis = weakThis.get();
                    const auto control = weakTerm.get();
                    if (!strongThis || !control)
                        return;
                    const auto paneIdStr = strongThis->_FindSessionIdForControl(control);
                    if (paneIdStr.empty())
                        return;
                    constexpr std::wstring_view shellPrompt = L"osc:133;A";
                    const std::wstring_view sequence{ seq.c_str(), seq.size() };
                    const auto promptProgressReceipt = 0;

                    // Dispatch to UI thread for the `_FindTabIdForSessionId` walk
                    // of `_tabs` and the protocol event raise. Fire-and-forget —
                    // don't block the connection reader thread.
                    strongThis->Dispatcher().RunAsync(
                        winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                        [weakThis, weakTerm, paneIdStr, seq, publication, promptProgressReceipt]() {
                            if (publication && !publication->load(std::memory_order_acquire))
                            {
                                return;
                            }
                            auto page = weakThis.get();
                            if (!page)
                                return;
                            const auto control = weakTerm.get();
                            if (!control || page->_FindSessionIdForControl(control) != paneIdStr)
                            {
                                return;
                            }

                            auto seqStr = winrt::to_string(seq);
                            static constexpr std::string_view osc133Prefix = "osc:133;";
                            const bool isOsc133 = seqStr.starts_with(osc133Prefix);
                            const auto osc133Payload = isOsc133 ? std::string_view{ seqStr }.substr(osc133Prefix.size()) : std::string_view{};
                            const bool isShellPrompt = isOsc133 && osc133Payload.substr(0, osc133Payload.find(';')) == "A";
                            const bool isRichTabContextEvent =
                                seqStr.starts_with("osc:7;") ||
                                seqStr.starts_with("osc:9;9;") ||
                                seqStr.starts_with("osc:9001;ShellType;");
                            static constexpr std::string_view resumeCommandPrefix = "osc:9001;Resume;";
                            const bool isResumeCommandEvent = seqStr.starts_with(resumeCommandPrefix);
                            if (!isOsc133 && !isRichTabContextEvent && !isResumeCommandEvent)
                            {
                                return;
                            }

                            Json::Value promptContext;
                            if (isOsc133 || isRichTabContextEvent)
                            {
                                if (const auto richTabControl = weakTerm.get())
                                {
                                    const bool isConEmuCwd = seqStr.starts_with("osc:9;9;");
                                    const bool isUriCwd = seqStr.starts_with("osc:7;");
                                    const bool isCwdOsc = isConEmuCwd || isUriCwd;
                                    auto* const cwdBroker = isCwdOsc && Feature_RichTabProviders::IsEnabled() ?
                                                                &::Microsoft::Terminal::RichTab::Provider::ProviderBroker::Instance() :
                                                                nullptr;
                                    const bool traceCwd = cwdBroker && cwdBroker->DiagnosticsEnabled();
                                    std::optional<std::filesystem::path> reportedCwd;
                                    auto oscOutcome = ::Microsoft::Terminal::RichTab::Provider::CwdDiagnosticOutcome::Unmatched;
                                    ::Microsoft::Terminal::RichTab::Provider::ProviderBroker::AttachmentId attachment{ 0 };
                                    if (traceCwd)
                                    {
                                        try
                                        {
                                            const auto prefixLength = isUriCwd ? std::wstring_view{ L"osc:7;" }.size() : std::wstring_view{ L"osc:9;9;" }.size();
                                            auto raw = std::wstring_view{ seq.c_str(), seq.size() }.substr(prefixLength);
                                            if (isConEmuCwd && raw.size() >= 3 && raw.front() == L'"' && raw.back() == L'"')
                                            {
                                                raw = raw.substr(1, raw.size() - 2);
                                            }
                                            if (raw.size() <= 32768)
                                            {
                                                std::wstring decoded;
                                                if (isUriCwd)
                                                {
                                                    decoded.assign(raw);
                                                    auto length = static_cast<DWORD>(decoded.size());
                                                    if (SUCCEEDED(PathCreateFromUrlW(decoded.data(), decoded.data(), &length, 0)))
                                                    {
                                                        decoded.resize(length);
                                                        if (til::is_legal_path(decoded))
                                                        {
                                                            reportedCwd = std::filesystem::path{ decoded };
                                                        }
                                                    }
                                                }
                                                else
                                                {
                                                    reportedCwd = std::filesystem::path{ raw };
                                                }
                                                if (reportedCwd)
                                                {
                                                    const auto coreCwd = richTabControl.WorkingDirectory();
                                                    if (reportedCwd->native() == std::wstring_view{ coreCwd.c_str(), coreCwd.size() })
                                                    {
                                                        oscOutcome = ::Microsoft::Terminal::RichTab::Provider::CwdDiagnosticOutcome::Matched;
                                                    }
                                                }
                                            }
                                            const auto key = reinterpret_cast<uintptr_t>(winrt::get_abi(richTabControl));
                                            {
                                                std::lock_guard lock{ page->_richTabAttachmentsMutex };
                                                if (const auto found = page->_richTabAttachments.find(key);
                                                    found != page->_richTabAttachments.end())
                                                {
                                                    attachment = found->second.id;
                                                }
                                            }
                                            if (attachment != 0)
                                            {
                                                cwdBroker->TraceCwd(
                                                    page->_FindSessionIdForControl(richTabControl),
                                                    attachment,
                                                    ::Microsoft::Terminal::RichTab::Provider::CwdDiagnosticStage::OscReceived,
                                                    oscOutcome,
                                                    reportedCwd);
                                            }
                                        }
                                        catch (...)
                                        {
                                        }
                                    }
                                    page->_AttachOrUpdateRichTabControl(richTabControl);
                                    if (traceCwd)
                                    {
                                        if (attachment == 0)
                                        {
                                            const auto key = reinterpret_cast<uintptr_t>(winrt::get_abi(richTabControl));
                                            {
                                                std::lock_guard lock{ page->_richTabAttachmentsMutex };
                                                if (const auto found = page->_richTabAttachments.find(key);
                                                    found != page->_richTabAttachments.end())
                                                {
                                                    attachment = found->second.id;
                                                }
                                            }
                                            if (attachment != 0)
                                            {
                                                cwdBroker->TraceCwd(
                                                    page->_FindSessionIdForControl(richTabControl),
                                                    attachment,
                                                    ::Microsoft::Terminal::RichTab::Provider::CwdDiagnosticStage::OscReceived,
                                                    oscOutcome,
                                                    reportedCwd);
                                            }
                                        }
                                        if (attachment != 0)
                                        {
                                            cwdBroker->TraceCwd(
                                                page->_FindSessionIdForControl(richTabControl),
                                                attachment,
                                                ::Microsoft::Terminal::RichTab::Provider::CwdDiagnosticStage::ContextObserved,
                                                ::Microsoft::Terminal::RichTab::Provider::CwdDiagnosticOutcome::Observed);
                                        }
                                    }
                                    if (seqStr.starts_with("osc:133;D"))
                                    {
                                        page->_NotifyRichTabControl(
                                            richTabControl,
                                            ::Microsoft::Terminal::RichTab::Provider::ActivationEvent::CommandFinished);
                                    }
                                }
                            }
                            if (isRichTabContextEvent)
                            {
                                return;
                            }

                            const auto tabIdStr = page->_FindTabIdForSessionId(paneIdStr);

                            if (isOsc133 && seqStr.starts_with("osc:133;D"))
                            {
                                page->_CompleteInteractiveResumeBinding(paneIdStr, tabIdStr);
                            }

                            Json::Value params;
                            params["pane_id"] = paneIdStr;
                            if (!tabIdStr.empty())
                            {
                                params["tab_id"] = tabIdStr;
                            }
                            // Legacy prompt consumers need the mark, not optional payload.
                            params["sequence"] = isShellPrompt ? "osc:133;A" : seqStr;
                            if (!promptContext.isNull())
                            {
                                params["foreground_retirement"] = std::move(promptContext);
                            }
                            page->_RaiseProtocolEvent("vt_sequence", params);
                        });
                });

            term.ConnectionStateChanged(
                [weakThis = get_weak(), weakTerm, publication](const auto& /*sender*/, auto&&) {
                    if (publication && !publication->load(std::memory_order_acquire))
                    {
                        return;
                    }
                    auto strongThis = weakThis.get();
                    if (!strongThis)
                        return;

                    // NOTE: `sender` here is NOT the TermControl. TermControl
                    // bubble-forwards this event from its inner ControlCore via
                    // BUBBLED_FORWARDED_TYPED_EVENT, which passes the original
                    // sender through unchanged. So `sender` is the ControlCore
                    // and `try_as<TermControl>()` always returns null, which
                    // would leave stateStr permanently "unknown" and the switch
                    // dead code. Read state from the captured weakTerm instead.
                    auto control = weakTerm.get();
                    if (!control)
                        return;

                    std::string stateStr;
                    switch (control.ConnectionState())
                    {
                    case ConnectionState::Connected:
                        stateStr = "connected";
                        break;
                    case ConnectionState::Closed:
                        stateStr = "closed";
                        break;
                    case ConnectionState::Failed:
                        stateStr = "failed";
                        break;
                    default:
                        return;
                    }

                    std::optional<bool> processStarted;
                    if (stateStr == "failed")
                    {
                        if (const auto connection = control.Connection().try_as<ConptyConnection>())
                        {
                            processStarted = connection.ProcessStarted();
                        }
                    }

                    // Resolve the pane id SYNCHRONOUSLY here, while the
                    // control is still alive. If we deferred it into the
                    // dispatched lambda below, a `Closed` event raised as
                    // part of tab teardown would race with the
                    // TermControl/Connection destructors: by the time the
                    // UI thread runs the dispatched continuation,
                    // `weakTerm.get()` returns null and the event is
                    // dropped silently — leaving wta's session-list row
                    // stuck at Idle after the user closed the tab.
                    // `_FindSessionIdForControl` only reads
                    // `control.Connection().SessionId()`, no `_tabs`
                    // access, so it is safe off the UI thread.
                    const auto paneIdStr = strongThis->_FindSessionIdForControl(control);
                    if (paneIdStr.empty())
                        return;

                    // Dispatch only the actual event raise (and the
                    // `tab_id` lookup, which DOES touch `_tabs`) to the
                    // UI thread. The captured `paneIdStr` is a plain
                    // std::string and survives the term's destruction;
                    // `tab_id` falls back to empty when the term is
                    // already gone, but the event still fires with the
                    // pane_id so wta's PaneClosed prune can run.
                    strongThis->Dispatcher().RunAsync(
                        winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                        [weakThis, weakTerm, paneIdStr, stateStr, processStarted, publication]() {
                            if (publication && !publication->load(std::memory_order_acquire))
                            {
                                return;
                            }
                            auto page = weakThis.get();
                            if (!page)
                                return;
                            auto term2 = weakTerm.get();
                            if (term2)
                            {
                                if (stateStr == "connected")
                                {
                                    page->_AttachOrUpdateRichTabControl(term2);
                                }
                                else
                                {
                                    page->_DetachRichTabControl(term2);
                                }
                            }
                            const auto tabIdStr = term2 ? page->_FindTabIdForControl(term2) : std::string{};
                            if (stateStr == "closed" || stateStr == "failed")
                            {
                                page->_TryRaiseTerminalEndStateEvent(paneIdStr, stateStr, tabIdStr, processStarted);
                            }
                            else
                            {
                                page->_RaiseConnectionStateEvent(paneIdStr, stateStr, tabIdStr);
                            }
                        });
                });
        }

        // Don't even register for the event if the feature is compiled off.
        if constexpr (Feature_ShellCompletions::IsEnabled())
        {
            term.CompletionsChanged({ get_weak(), &TerminalPage::_ControlCompletionsChangedHandler });
        }
        winrt::weak_ref<TermControl> weakTerm{ term };
        term.ContextMenu().Opening([weak = get_weak(), weakTerm](auto&& sender, auto&& /*args*/) {
            if (const auto& page{ weak.get() })
            {
                page->_PopulateContextMenu(weakTerm.get(), sender.try_as<MUX::Controls::CommandBarFlyout>(), false);
            }
        });
        term.SelectionContextMenu().Opening([weak = get_weak(), weakTerm](auto&& sender, auto&& /*args*/) {
            if (const auto& page{ weak.get() })
            {
                page->_PopulateContextMenu(weakTerm.get(), sender.try_as<MUX::Controls::CommandBarFlyout>(), true);
            }
        });
        if constexpr (Feature_QuickFix::IsEnabled())
        {
            term.QuickFixMenu().Opening([weak = get_weak(), weakTerm](auto&& sender, auto&& /*args*/) {
                if (const auto& page{ weak.get() })
                {
                    page->_PopulateQuickFixMenu(weakTerm.get(), sender.try_as<Controls::MenuFlyout>());
                }
            });
        }
    }

    // Method Description:
    // - Connects event handlers to the Tab for events that we want to
    //   handle. This includes:
    //    * the TitleChanged event, for changing the text of the tab
    //    * the Color{Selected,Cleared} events to change the color of a tab.
    // Arguments:
    // - hostingTab: The Tab that's hosting this TermControl instance
    void TerminalPage::_RegisterTabEvents(Tab& hostingTab)
    {
        auto weakTab{ hostingTab.get_weak() };
        auto weakThis{ get_weak() };
        hostingTab.TabStatus().PropertyChanged([weakTab, weakThis](auto&&, const WUX::Data::PropertyChangedEventArgs& args) {
            if (args.PropertyName() == L"IsKeepRunning")
            {
                const auto page = weakThis.get();
                const auto tab = weakTab.get();
                if (page && tab)
                {
                    winrt::get_self<implementation::ContentManager>(page->_manager)->UpdateKeepRunningTab(*tab);
                }
            }
        });
        if (hostingTab.KeepRunning())
        {
            winrt::get_self<implementation::ContentManager>(_manager)->UpdateKeepRunningTab(hostingTab);
        }
        // PropertyChanged is the generic mechanism by which the Tab
        // communicates changes to any of its observable properties, including
        // the Title
        hostingTab.PropertyChanged([weakTab, weakThis](auto&&, const WUX::Data::PropertyChangedEventArgs& args) {
            auto page{ weakThis.get() };
            auto tab{ weakTab.get() };
            if (page && tab)
            {
                const auto propertyName = args.PropertyName();
                if (propertyName == L"Title")
                {
                    page->_UpdateTitle(*tab);
                    page->_ApplyTabListProjection(*tab, false);
                }
                else if ((propertyName == L"Icon" || propertyName == L"ToolTip") && page->_isVerticalLayout &&
                         !page->_DeferSidebarUpdates())
                {
                    const auto strip = winrt::get_self<TabStrip>(page->_tabStrip);
                    if (const auto display = strip->DisplayItemForTab(tab->TabViewItem()))
                    {
                        strip->SetTabPresentation(display, tab->Title(), tab->Icon(), true);
                    }
                    if (propertyName == L"ToolTip")
                    {
                        page->_ApplyTabListProjection(*tab, false, false);
                    }
                }
                else if (propertyName == L"Content")
                {
                    if (*tab == page->_GetFocusedTab())
                    {
                        const auto children = page->_tabContent.Children();

                        children.Clear();
                        if (auto content = tab->Content())
                        {
                            page->_tabContent.Children().Append(std::move(content));
                            tab->Focus(FocusState::Programmatic);
                        }
                    }
                }
            }
        });

        // Add an event handler for when the terminal or tab wants to set a
        // progress indicator on the taskbar
        hostingTab.TaskbarProgressChanged({ get_weak(), &TerminalPage::_SetTaskbarProgressHandler });

        hostingTab.RestartTerminalRequested({ get_weak(), &TerminalPage::_restartPaneConnection });
    }

    // Method Description:
    // - Helper to manually exit "zoom" when certain actions take place.
    //   Anything that modifies the state of the pane tree should probably
    //   un-zoom the focused pane first, so that the user can see the full pane
    //   tree again. These actions include:
    //   * Splitting a new pane
    //   * Closing a pane
    //   * Moving focus between panes
    //   * Resizing a pane
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::_UnZoomIfNeeded()
    {
        if (const auto activeTab{ _GetFocusedTabImpl() })
        {
            if (activeTab->IsZoomed())
            {
                // Remove the content from the tab first, so Pane::UnZoom can
                // re-attach the content to the tree w/in the pane
                _tabContent.Children().Clear();
                // In ExitZoom, we'll change the Tab's Content(), triggering the
                // content changed event, which will re-attach the tab's new content
                // root to the tree.
                activeTab->ExitZoom();
            }
        }
    }

    // Method Description:
    // - Attempt to move focus between panes, as to focus the child on
    //   the other side of the separator. See Pane::NavigateFocus for details.
    // - Moves the focus of the currently focused tab.
    // Arguments:
    // - direction: The direction to move the focus in.
    // Return Value:
    // - Whether changing the focus succeeded. This allows a keychord to propagate
    //   to the terminal when no other panes are present (GH#6219)
    bool TerminalPage::_MoveFocus(const FocusDirection& direction)
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            return tabImpl->NavigateFocus(direction);
        }
        return false;
    }

    // Method Description:
    // - Attempt to swap the positions of the focused pane with another pane.
    //   See Pane::SwapPane for details.
    // Arguments:
    // - direction: The direction to move the focused pane in.
    // Return Value:
    // - true if panes were swapped.
    bool TerminalPage::_SwapPane(const FocusDirection& direction)
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            _UnZoomIfNeeded();
            return tabImpl->SwapPane(direction);
        }
        return false;
    }

    TermControl TerminalPage::_GetActiveControl() const
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            return tabImpl->GetActiveTerminalControl();
        }
        return nullptr;
    }

    winrt::TerminalApp::CommandPalette TerminalPage::LoadCommandPalette()
    {
        if (const auto p = CommandPaletteElement())
        {
            return p;
        }

        return _loadCommandPaletteSlowPath();
    }
    bool TerminalPage::_commandPaletteIs(WUX::Visibility visibility)
    {
        const auto p = CommandPaletteElement();
        return p && p.Visibility() == visibility;
    }

    winrt::TerminalApp::CommandPalette TerminalPage::_loadCommandPaletteSlowPath()
    {
        const auto p = FindName(L"CommandPaletteElement").as<winrt::TerminalApp::CommandPalette>();

        p.SetActionMap(_settings.ActionMap());

        // Keep an explicit sidebar focus destination when focus loss dismisses the palette.
        p.RegisterPropertyChangedCallback(UIElement::VisibilityProperty(), [this](auto&&, auto&&) {
            if (_commandPaletteIs(Visibility::Collapsed))
            {
                const auto palette = winrt::get_self<implementation::CommandPalette>(CommandPaletteElement());
                if (!palette->DismissedByFocusLoss() || !_SidebarFocusedControl())
                {
                    _FocusActiveControl(nullptr, nullptr);
                }
            }
        });
        p.DispatchCommandRequested({ this, &TerminalPage::_OnDispatchCommandRequested });
        p.CommandLineExecutionRequested({ this, &TerminalPage::_OnCommandLineExecutionRequested });
        p.SwitchToTabRequested({ this, &TerminalPage::_OnSwitchToTabRequested });
        p.PreviewAction({ this, &TerminalPage::_PreviewActionHandler });

        return p;
    }

    SuggestionsControl TerminalPage::LoadSuggestionsUI()
    {
        if (const auto p = SuggestionsElement())
        {
            return p;
        }

        return _loadSuggestionsElementSlowPath();
    }
    bool TerminalPage::_suggestionsControlIs(WUX::Visibility visibility)
    {
        const auto p = SuggestionsElement();
        return p && p.Visibility() == visibility;
    }

    SuggestionsControl TerminalPage::_loadSuggestionsElementSlowPath()
    {
        const auto p = FindName(L"SuggestionsElement").as<SuggestionsControl>();

        p.RegisterPropertyChangedCallback(UIElement::VisibilityProperty(), [this](auto&&, auto&&) {
            if (SuggestionsElement().Visibility() == Visibility::Collapsed)
            {
                _FocusActiveControl(nullptr, nullptr);
            }
        });
        p.DispatchCommandRequested({ this, &TerminalPage::_OnDispatchCommandRequested });
        p.PreviewAction({ this, &TerminalPage::_PreviewActionHandler });

        return p;
    }

    // Method Description:
    // - Warn the user that they are about to close all open windows, then
    //   signal that we want to close everything.
    safe_void_coroutine TerminalPage::RequestQuit()
    {
        const auto setting = _settings.GlobalSettings().ConfirmOnClose();
        if (setting != ConfirmOnClose::Never && !_displayingCloseDialog)
        {
            _displayingCloseDialog = true;

            const auto weak = get_weak();
            auto warningResult = co_await _ShowConfirmCloseDialog(ConfirmCloseDialogKind::CloseAll);
            const auto strong = weak.get();
            if (!strong)
            {
                co_return;
            }

            _displayingCloseDialog = false;

            if (warningResult != ContentDialogResult::Primary)
            {
                co_return;
            }
        }

        QuitRequested.raise(nullptr, nullptr);
    }

    std::vector<ActionAndArgs> TerminalPage::_BuildPersistedTabActions(Tab* tab, const bool elevated)
    {
        (void)elevated;
        auto actions = tab->BuildStartupActions(BuildStartupKind::Persist);
        return actions;
    }

    WindowLayout TerminalPage::GetWindowLayout()
    {
        // This method may be called for a window even if it hasn't had a tab yet or lost all of them.
        // We shouldn't persist such windows.
        const auto tabCount = _tabs.Size();
        if (_startupState != StartupState::Initialized || tabCount == 0)
        {
            return nullptr;
        }

        std::vector<ActionAndArgs> actions;
        uint32_t persistedTabCount = 0;
        std::optional<uint32_t> focusedTabIndex;
        const auto focusedTab = _GetFocusedTab();
        // Use the same elevation check as ApplicationState's choice of state file.
        const auto elevated = ::Microsoft::Console::Utils::IsRunningElevated();

        for (auto tab : _tabs)
        {
            auto t = winrt::get_self<implementation::Tab>(tab);
            auto tabActions = _BuildPersistedTabActions(t, elevated);
            if (tabActions.empty())
            {
                continue;
            }
            if (tab == focusedTab)
            {
                focusedTabIndex = persistedTabCount;
            }
            ++persistedTabCount;
            actions.insert(actions.end(), std::make_move_iterator(tabActions.begin()), std::make_move_iterator(tabActions.end()));
        }

        // Avoid persisting a window with zero tabs, because `BuildStartupActions` happened to return an empty vector.
        if (actions.empty())
        {
            return nullptr;
        }

        // if the focused tab was not the last tab, restore that
        if (focusedTabIndex && *focusedTabIndex != persistedTabCount - 1)
        {
            ActionAndArgs action;
            action.Action(ShortcutAction::SwitchToTab);
            SwitchToTabArgs switchToTabArgs{ *focusedTabIndex };
            action.Args(switchToTabArgs);

            actions.emplace_back(std::move(action));
        }

        // If the user set a custom name, save it
        if (const auto& windowName{ _WindowProperties.WindowName() }; !windowName.empty())
        {
            ActionAndArgs action;
            action.Action(ShortcutAction::RenameWindow);
            RenameWindowArgs args{ windowName };
            action.Args(args);

            actions.emplace_back(std::move(action));
        }

        WindowLayout layout;
        layout.TabLayout(winrt::single_threaded_vector<ActionAndArgs>(std::move(actions)));
        layout.SidebarCollapsed({ _isVerticalRailCollapsed });

        auto mode = LaunchMode::DefaultMode;
        WI_SetFlagIf(mode, LaunchMode::FullscreenMode, _isFullscreen);
        WI_SetFlagIf(mode, LaunchMode::FocusMode, _isInFocusMode);
        WI_SetFlagIf(mode, LaunchMode::MaximizedMode, _isMaximized);

        layout.LaunchMode({ mode });

        // The page includes the in-page tab row and bottom toolbar. Keep the
        // separate content size so older versions can still restore this layout.
        layout.InitialPageSize(winrt::Windows::Foundation::Size{ static_cast<float>(ActualWidth()), static_cast<float>(ActualHeight()) });
        layout.InitialSize(winrt::Windows::Foundation::Size{ static_cast<float>(_tabContent.ActualWidth()), static_cast<float>(_tabContent.ActualHeight()) });

        // We don't actually know our own position. So we have to ask the window
        // layer for that.
        const auto launchPosRequest{ winrt::make<LaunchPositionRequest>() };
        RequestLaunchPosition.raise(*this, launchPosRequest);
        layout.InitialPosition(launchPosRequest.Position());

        return layout;
    }

    WindowLayout TerminalPage::GetStartupRestoreLayout()
    {
        if (_windowCloseAccepted && _closingStartupRestoreLayout)
        {
            return _closingStartupRestoreLayout;
        }
        return _AppendKeptTabsToStartupLayout(GetWindowLayout());
    }

    WindowLayout TerminalPage::_AppendKeptTabsToStartupLayout(const WindowLayout& visibleLayout)
    {
        std::unordered_set<winrt::guid> savedTabs;
        for (const auto& tab : _tabs)
        {
            savedTabs.emplace(winrt::guid{ _GetTabImpl(tab)->StableId() });
        }

        std::vector<ActionAndArgs> extraActions;
        const auto available = _manager.KeptGroups();
        for (const auto& owner : _manager.KeptPages())
        {
            const auto page = winrt::get_self<TerminalPage>(owner);
            for (const auto& tab : _manager.KeptTabs(owner))
            {
                const auto impl = winrt::get_self<Tab>(tab);
                const winrt::guid id{ impl->StableId() };
                if (!available.HasKey(id) || !savedTabs.emplace(id).second)
                {
                    continue;
                }
                auto actions = page->_BuildPersistedTabActions(impl, ::Microsoft::Console::Utils::IsRunningElevated());
                extraActions.insert(extraActions.end(), std::make_move_iterator(actions.begin()), std::make_move_iterator(actions.end()));
            }
        }
        if (extraActions.empty())
        {
            return visibleLayout;
        }

        WindowLayout layout;
        layout.SidebarCollapsed({ _isVerticalRailCollapsed });
        std::vector<ActionAndArgs> actions;
        uint32_t visibleTabCount = 0;
        std::optional<uint32_t> focusedTabIndex;
        if (visibleLayout)
        {
            for (const auto& action : visibleLayout.TabLayout())
            {
                actions.emplace_back(action);
                if (action.Action() == ShortcutAction::NewTab || action.Action() == ShortcutAction::OpenSettings)
                {
                    focusedTabIndex = visibleTabCount++;
                }
                else if (action.Action() == ShortcutAction::SwitchToTab)
                {
                    focusedTabIndex = action.Args().as<SwitchToTabArgs>().TabIndex();
                }
            }
            layout.InitialPosition(visibleLayout.InitialPosition());
            layout.InitialSize(visibleLayout.InitialSize());
            layout.InitialPageSize(visibleLayout.InitialPageSize());
            layout.LaunchMode(visibleLayout.LaunchMode());
        }
        actions.insert(actions.end(), std::make_move_iterator(extraActions.begin()), std::make_move_iterator(extraActions.end()));
        if (focusedTabIndex)
        {
            actions.emplace_back(ShortcutAction::SwitchToTab, SwitchToTabArgs{ *focusedTabIndex });
        }
        layout.TabLayout(winrt::single_threaded_vector<ActionAndArgs>(std::move(actions)));
        return layout;
    }

    void TerminalPage::PersistState()
    {
        // There are two persistence mechanisms in play here:
        //   * PersistedWindowLayouts (vector) — consumed on next startup to
        //     re-open a matching set of windows. Cleared after restore.
        //   * PersistedWorkspaces (name-keyed map) — the full layout of a
        //     named window, claimed by name on demand via
        //     ApplicationState::TakeWorkspace.
        //
        // For named windows we save the full layout into the workspace map
        // and drop a lightweight `openWorkspace` stub into the generic vector,
        // so the generic restore path re-opens the named window which in
        // turn claims its own workspace. Unnamed windows don't have a stable
        // key, so their full layout is stored directly in the vector.
        ::Microsoft::Terminal::WindowPersistence::AppendLayout(
            ApplicationState::SharedInstance(), { GetWindowLayout(), _WindowProperties.WindowName() });
    }

    // Method Description:
    // - Determines whether a close-window action should show a confirmation
    //   dialog, based on the confirmOnClose setting and the current window state.
    // Arguments:
    // - <none>
    // Return Value:
    // - true, if a warning dialog should be shown before closing the window
    bool TerminalPage::_ShouldWarnOnClose() const
    {
        const auto setting = _settings.GlobalSettings().ConfirmOnClose();
        switch (setting)
        {
        case ConfirmOnClose::Always:
            return true;
        case ConfirmOnClose::Automatic:
        {
            if (_tabs.Size() == 0)
            {
                return false;
            }
            // Warn if there's more than one tab, or the one tab has more than one pane.
            return _HasMultipleTabs() || _GetTabImpl(_tabs.GetAt(0))->GetLeafPaneCount() > 1;
        }
        case ConfirmOnClose::Never:
        default:
            return false;
        }
    }

    // Method Description:
    // - Determines whether closing a specific tab should show a confirmation
    //   dialog, based on the confirmOnClose setting and the tab's state.
    // Arguments:
    // - tab: The tab being closed
    // Return Value:
    // - true, if a warning dialog should be shown before closing the tab
    bool TerminalPage::_ShouldWarnOnCloseTab(const winrt::com_ptr<Tab>& tab) const
    {
        const auto setting = _settings.GlobalSettings().ConfirmOnClose();
        switch (setting)
        {
        case ConfirmOnClose::Always:
            return true;
        case ConfirmOnClose::Automatic:
            // Warn if this tab has more than one pane.
            return tab->GetLeafPaneCount() > 1;
        case ConfirmOnClose::Never:
        default:
            return false;
        }
    }

    // Method Description:
    // - Close the terminal app. If the confirmOnClose setting indicates we should
    //   warn for the current window state, show a warning dialog.
    safe_void_coroutine TerminalPage::CloseWindow()
    {
        if (_windowCloseAccepted || _displayingCloseDialog)
        {
            co_return;
        }
        // FRE can leave this window empty while other tabs are already headless.
        if (_tabs.Size() != 0 && _ShouldWarnOnClose() &&
            !_displayingCloseDialog)
        {
            if (_newTabButton && _newTabButton.Flyout())
            {
                _newTabButton.Flyout().Hide();
            }
            _DismissTabContextMenus();
            _displayingCloseDialog = true;

            const auto weak = get_weak();
            auto warningResult = co_await _ShowConfirmCloseDialog(ConfirmCloseDialogKind::Window);
            // Hold a strong reference to `this` after the co_await; we may
            // be the last holder if the window was already being torn down.
            auto strong = weak.get();
            if (!strong)
            {
                co_return;
            }

            _displayingCloseDialog = false;

            if (warningResult != ContentDialogResult::Primary)
            {
                co_return;
            }
        }

        try
        {
            _SaveWorkspaceIfNeeded();
        }
        CATCH_LOG()
        const auto keepAlive = get_strong();
        WindowLayout closingLayout{ nullptr };
        try
        {
            if (_settings.GlobalSettings().ShouldUsePersistedLayout())
            {
                // Capture every tab before Keep running removes it from this window.
                closingLayout = GetWindowLayout();
                _closingStartupRestoreLayout = _AppendKeptTabsToStartupLayout(closingLayout);
                if (_settings.GlobalSettings().FirstWindowPreference() == FirstWindowPreference::PersistedLayoutAndContent)
                {
                    const std::filesystem::path directory{ std::wstring_view{ CascadiaSettings::SettingsDirectory() } };
                    ::Microsoft::Terminal::WindowPersistence::PersistBuffers(
                        Panes(), directory, IsRunningElevated());
                    ::Microsoft::Terminal::WindowPersistence::PersistBuffers(
                        _manager.KeptPanes(), directory, IsRunningElevated());
                }
            }
        }
        CATCH_LOG()
        const auto selectedTab = _GetFocusedTabImpl();
        const auto selectedTabId = selectedTab ? winrt::guid{ selectedTab->StableId() } : winrt::guid{};
        _windowCloseAccepted = true;
        auto rollback = wil::scope_exit([&]() noexcept {
            _windowCloseAccepted = false;
            _closingStartupRestoreLayout = nullptr;
        });
        const std::vector<winrt::TerminalApp::Tab> closingTabs{ _tabs.begin(), _tabs.end() };
        std::optional<KeptWindowGeometry> keptGeometry;
        if (std::ranges::any_of(closingTabs, [](const auto& tab) { return winrt::get_self<Tab>(tab)->KeepRunning(); }))
        {
            // Removing the first tab may change page layout. All tabs from this
            // close must retain the same pre-detach size and native origin.
            keptGeometry = winrt::get_self<ContentManager>(_manager)->CaptureKeptWindowGeometry(*this);
        }
        for (const auto& tab : closingTabs)
        {
            _KeepTabRunning(_GetTabImpl(tab), keptGeometry ? &*keptGeometry : nullptr);
        }
        winrt::get_self<ContentManager>(_manager)->MarkKeptGroupSelectedOnWindowClose(*this, selectedTabId);
        rollback.release();
        CloseWindowRequested.raise(*this, closingLayout);
    }

    void TerminalPage::ShutdownPanes()
    {
        if (std::exchange(_windowPanesShutdown, true))
        {
            return;
        }
        for (const auto& tab : _tabs)
        {
            try
            {
                if (const auto impl = _GetTabImpl(tab))
                {
                    _NotifyPanesClosing(impl->GetRootPane());
                }
            }
            CATCH_LOG()
            try
            {
                tab.Shutdown();
            }
            CATCH_LOG()
        }
    }

    std::vector<IPaneContent> TerminalPage::Panes() const
    {
        std::vector<IPaneContent> panes;

        for (const auto tab : _tabs)
        {
            const auto impl = _GetTabImpl(tab);
            if (!impl)
            {
                continue;
            }

            impl->GetRootPane()->WalkTree([&](auto&& pane) {
                if (auto content = pane->GetContent())
                {
                    panes.push_back(std::move(content));
                }
            });
        }

        return panes;
    }

    // Method Description:
    // - Move the viewport of the terminal of the currently focused tab up or
    //      down a number of lines.
    // Arguments:
    // - scrollDirection: ScrollUp will move the viewport up, ScrollDown will move the viewport down
    // - rowsToScroll: a number of lines to move the viewport. If not provided we will use a system default.
    void TerminalPage::_Scroll(ScrollDirection scrollDirection, const Windows::Foundation::IReference<uint32_t>& rowsToScroll)
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            uint32_t realRowsToScroll;
            if (rowsToScroll == nullptr)
            {
                // The magic value of WHEEL_PAGESCROLL indicates that we need to scroll the entire page
                realRowsToScroll = _systemRowsToScroll == WHEEL_PAGESCROLL ?
                                       tabImpl->GetActiveTerminalControl().ViewHeight() :
                                       _systemRowsToScroll;
            }
            else
            {
                // use the custom value specified in the command
                realRowsToScroll = rowsToScroll.Value();
            }
            auto scrollDelta = _ComputeScrollDelta(scrollDirection, realRowsToScroll);
            tabImpl->Scroll(scrollDelta);
        }
    }

    static std::vector<ActionAndArgs> _buildPaneTransferActions(const std::shared_ptr<Pane>& pane)
    {
        auto state = pane->BuildStartupActions(0, 1, BuildStartupKind::Content);
        state.args.insert(state.args.begin(),
                          ActionAndArgs{ ShortcutAction::SplitPane,
                                         SplitPaneArgs{ SplitType::Manual, SplitDirection::Right, 0.5f,
                                                        state.firstPane->GetTerminalArgsForPane(BuildStartupKind::Content) } });
        return std::move(state.args);
    }
    // Detach a tree of panes from this terminal. Helper used for moving panes
    // and tabs to other windows.
    void TerminalPage::_DetachPaneFromWindow(std::shared_ptr<Pane> pane,
                                             const winrt::com_ptr<Tab>& sourceTab,
                                             const uint64_t firstPaneContentId)
    {
        (void)sourceTab;
        (void)firstPaneContentId;
        _ReleaseRichTabAttachments(pane);
        pane->WalkTree([&](auto p) {
            if (const auto& control{ p->GetTerminalControl() })
            {
                _manager.Detach(control);
            }
        });
    }

    void TerminalPage::_DetachTabFromWindow(const winrt::com_ptr<Tab>& tab)
    {
        // Detach the root pane, which will act like the whole tab got detached.
        if (const auto rootPane = tab->GetRootPane())
        {
            const auto state = rootPane->BuildStartupActions(0, 1, BuildStartupKind::Content);
            const auto firstControl = state.firstPane ? state.firstPane->GetTerminalControl() : nullptr;
            _DetachPaneFromWindow(rootPane, tab, firstControl ? firstControl.ContentId() : 0);
        }
    }

    // Method Description:
    // - Serialize these actions to json, and raise them as a RequestMoveContent
    //   event. Our Window will raise that to the window manager / monarch, who
    //   will dispatch this blob of json back to the window that should handle
    //   this.
    // - `actions` will be emptied into a winrt IVector as a part of this method
    //   and should be expected to be empty after this call.
    void TerminalPage::_MoveContent(std::vector<Settings::Model::ActionAndArgs>&& actions,
                                    const winrt::hstring& windowName,
                                    const uint32_t tabIndex,
                                    const winrt::com_ptr<Tab>& sourceTab,
                                    const std::shared_ptr<Pane>& sourcePane,
                                    const std::optional<winrt::Windows::Foundation::Point>& dragPoint)
    {
        const auto keepAlive = get_strong();
        const auto winRtActions{ winrt::single_threaded_vector<ActionAndArgs>(std::move(actions)) };
        const auto str{ ActionAndArgs::Serialize(winRtActions) };
        const auto wholeTab = winRtActions.GetAt(0).Action() != ShortcutAction::SplitPane;
        const auto transferId = ContentTransfer::Register(
            [weakThis = get_weak(), weakTab = sourceTab->get_weak(), weakPane = std::weak_ptr<Pane>{ sourcePane }, str, wholeTab, windowName](TerminalPage& target, uint32_t index) {
                const auto source = weakThis.get();
                const auto tab = weakTab.get();
                const auto pane = weakPane.lock();
                if (!source || !tab || !pane || source.get() == &target || !source->_GetTabIndex(*tab))
                {
                    return false;
                }
                bool belongsToSource = false;
                tab->GetRootPane()->WalkTree([&](const auto& candidate) {
                    belongsToSource |= candidate == pane;
                });
                if (!belongsToSource)
                {
                    return false;
                }
                auto current = wholeTab ? tab->BuildStartupActions(BuildStartupKind::Content) :
                                         _buildPaneTransferActions(pane);
                if (ActionAndArgs::Serialize(winrt::single_threaded_vector<ActionAndArgs>(std::move(current))) != str)
                {
                    return false;
                }
                const auto tabTitle = tab->Title();
                if (!target._AttachTransferredContent(*source, tab, pane, ActionAndArgs::Deserialize(str), index))
                {
                    return false;
                }
                try
                {
                    if (auto autoPeer = Automation::Peers::FrameworkElementAutomationPeer::FromElement(target))
                    {
                        const auto newWindow = windowName == L"new";
                        winrt::hstring announcement;
                        winrt::hstring activityId;
                        if (wholeTab)
                        {
                            announcement = newWindow ? RS_fmt(L"TerminalPage_TabMovedAnnouncement_NewWindow", tabTitle) :
                                                       RS_fmt(L"TerminalPage_TabMovedAnnouncement_Default", tabTitle, windowName);
                            activityId = newWindow ? L"TerminalPageMoveTabToNewWindow" : L"TerminalPageMoveTabToExistingWindow";
                        }
                        else
                        {
                            announcement = newWindow ? RS_(L"TerminalPage_PaneMovedAnnouncement_NewWindow") :
                                                       winrt::hstring{ RS_fmt(L"TerminalPage_PaneMovedAnnouncement_ExistingWindow2", windowName) };
                            activityId = newWindow ? L"TerminalPageMovePaneToNewWindow" : L"TerminalPageMovePaneToExistingWindow";
                        }
                        autoPeer.RaiseNotificationEvent(Automation::Peers::AutomationNotificationKind::ActionCompleted,
                                                        Automation::Peers::AutomationNotificationProcessing::ImportantMostRecent,
                                                        announcement,
                                                        activityId);
                    }
                }
                CATCH_LOG()
                return true;
            });
        auto cancelOnFailure = wil::scope_exit([&]() noexcept { ContentTransfer::Expire(transferId); });
        const auto request = winrt::make_self<RequestMoveContentArgs>(windowName,
                                                                      str,
                                                                      tabIndex);
        request->TransferId(transferId);
        if (dragPoint.has_value())
        {
            request->WindowPosition(*dragPoint);
        }
        RequestMoveContent.raise(*this, *request);
        ContentTransfer::ExpireAfterTimeout(transferId);
        cancelOnFailure.release();
    }

    bool TerminalPage::_MoveTab(winrt::com_ptr<Tab> tab, MoveTabArgs args)
    {
        const auto keepAlive = get_strong();
        if (!tab)
        {
            return false;
        }

        // If there was a windowId in the action, try to move it to the
        // specified window instead of moving it in our tab row.
        const auto windowId{ args.Window() };
        if (!windowId.empty())
        {
            // if the windowId is the same as our name, do nothing
            if (windowId == WindowProperties().WindowName() ||
                windowId == winrt::to_hstring(WindowProperties().WindowId()))
            {
                return true;
            }

            if (tab)
            {
                auto startupActions = tab->BuildStartupActions(BuildStartupKind::Content);
                _MoveContent(std::move(startupActions), windowId, 0, tab, tab->GetRootPane());
                return true;
            }
        }

        const auto direction = args.Direction();
        if (direction != MoveTabDirection::None)
        {
            if (_rearranging || _mutatingTabCollections)
            {
                return false;
            }
            const auto criteria = _ReadTabListCriteria();
            const auto owners = _BuildTabListSnapshot();
            const ::TerminalApp::TabListViewModel list{ owners, criteria };
            if (!list.Policy().searchEffective)
            {
                const auto state = list.StateFor(tab.get());
                if (!state || !state->navigationOrdinal)
                {
                    return false;
                }
            }
            const auto target = list.MoveTarget(tab.get(), direction == MoveTabDirection::Forward ? ::TerminalApp::TabListViewModel::MoveDirection::Next : ::TerminalApp::TabListViewModel::MoveDirection::Previous);
            if (target)
            {
                const auto current = _GetTabIndex(*tab);
                if (!current || target->canonicalIndex >= _tabs.Size() ||
                    _GetTabImpl(_tabs.GetAt(target->canonicalIndex)).get() != target->identity)
                {
                    return false;
                }
                _TryMoveTab(*current, gsl::narrow_cast<int32_t>(target->canonicalIndex));
            }
        }

        return true;
    }

    // When the tab's active pane changes, we'll want to lookup a new icon
    // for it. The Title change will be propagated upwards through the tab's
    // PropertyChanged event handler.
    void TerminalPage::_activePaneChanged(winrt::TerminalApp::Tab sender,
                                          Windows::Foundation::IInspectable /*args*/)
    {
        if (const auto tab{ _GetTabImpl(sender) })
        {
            if (tab->IsFocused())
            {
            }
            const auto tabStrip = _isVerticalLayout && _tabStrip ?
                                      winrt::get_self<implementation::TabStrip>(_tabStrip) :
                                      nullptr;
            const auto display = tabStrip ? tabStrip->DisplayItemForTab(tab->TabViewItem()) : nullptr;
            // Possibly update the icon of the tab.
            _UpdateTabIcon(*tab);
            _RefreshTabStripPaneItems(tab, display);

            if (const auto selected = _GetFocusedTabImpl(); selected && selected.get() == tab.get())
            {
                _updateThemeColors();

                // Update the taskbar progress as well. We'll raise our own
                // SetTaskbarProgress event here, to get tell the hosting
                // application to re-query this value from us.
                SetTaskbarProgress.raise(*this, nullptr);

                auto profile = tab->GetFocusedProfile();
                _UpdateBackground(profile);
            }
            _RefreshRichTabForTab(*tab, true, false);
            if (tabStrip && !_DeferSidebarUpdates())
            {
                tabStrip->SyncTabPresentation(display);
            }
            _ApplyTabListProjection(*tab, false, false);
        }

        _UpdateSidebarHistoryCurrentSession();
        _adjustProcessPriorityThrottled->Run();
    }

    void TerminalPage::_RefreshTabStripPaneItems(
        const winrt::com_ptr<Tab>& tab,
        const TerminalApp::TabStripDisplayItem& projectedDisplay)
    {
        if (!_DeferSidebarUpdates())
        {
            _RefreshTabStripPaneItemsCore(tab, projectedDisplay);
        }
    }

    void TerminalPage::_RefreshTabStripPaneItemsCore(
        const winrt::com_ptr<Tab>& tab,
        const TerminalApp::TabStripDisplayItem& projectedDisplay)
    {
        if (!_tabStrip || !_isVerticalLayout || !tab)
        {
            return;
        }

        const auto tabStrip = winrt::get_self<implementation::TabStrip>(_tabStrip);
        const auto display = projectedDisplay ? projectedDisplay :
                                                tabStrip->DisplayItemForTab(tab->TabViewItem());
        if (!display)
        {
            return;
        }

        _RefreshTabUnreadActivity(*tab);
        const auto visiblePanes = tab->GetVisiblePaneSnapshot();
        const auto activeSourcePane = _SourceTerminalPaneForTab(tab);
        const auto activeSourceContentId = activeSourcePane && activeSourcePane->ContentId() ?
                                               activeSourcePane->ContentId() :
                                               std::nullopt;
        const auto appendAutomationSegment = [](std::wstring& value, const std::wstring_view segment) {
            if (segment.empty())
            {
                return;
            }

            if (!value.empty())
            {
                value.append(L", ");
            }
            value.append(segment);
        };
        const auto progressAutomationText = [&](const Tab::VisiblePaneSnapshot& pane, const bool showPercent) -> winrt::hstring {
            if (pane.ProgressState == 0)
            {
                return {};
            }

            winrt::hstring status;
            switch (pane.ProgressState)
            {
            case 1:
                status = RS_(L"PaneProgressStatusNormal");
                break;
            case 2:
                status = RS_(L"PaneProgressStatusError");
                break;
            case 3:
                status = RS_(L"PaneProgressStatusIndeterminate");
                break;
            case 4:
                status = RS_(L"PaneProgressStatusPaused");
                break;
            default:
                return {};
            }
            if (pane.ProgressState == 3 || !showPercent)
            {
                return status;
            }

            return winrt::hstring{ fmt::format(FMT_COMPILE(L"{}, {}"), status, _FormatLocalizedPercentValue(gsl::narrow<uint32_t>(pane.ProgressValue))) };
        };
        size_t groupPaneCount = 0;
        bool headerProgressProjectedToPaneRows = false;
        const auto headerProgressSource = tab->GetCombinedTaskbarStateWithContentId();
        const auto showHeaderProgress = headerProgressSource.ShowsHeaderProgress();
        const auto headerProgressContentId = headerProgressSource.ContentId;
        std::vector<TerminalApp::TabStripPaneItem> items;
        for (const auto& pane : visiblePanes)
        {
            const auto projectedPane = _IsPaneRowProjectionEligible(pane);
            if (!projectedPane)
            {
                continue;
            }
            const auto sourcePane = tab->GetRootPane()->FindPaneByContentId(pane.ContentId);
            const auto sourceControl = sourcePane ? sourcePane->GetTerminalControl() : nullptr;
            auto item = winrt::make<TabStripPaneItem>(
                tab->TabViewItem(),
                pane.ContentId,
                pane.Icon,
                pane.Title,
                pane.IsActive || activeSourceContentId == pane.ContentId);
            const auto itemImpl = winrt::get_self<TabStripPaneItem>(item);
            itemImpl->ProgramStatusDetails(pane.Title);
            bool unreadNeedsAttention = false;
            itemImpl->ProgressState(pane.ProgressState);
            itemImpl->IsProgressRingActive(::Microsoft::Terminal::ProgressPresentation::HasVisibleProgress(pane.ProgressState, pane.ProgressValue));
            itemImpl->IsProgressRingIndeterminate(pane.ProgressState == 3);
            itemImpl->ProgressValue(gsl::narrow<uint32_t>(pane.ProgressValue));
            bool useLegacyRing = true;
            bool showLegacyPercent = true;
            const auto unreadStatus = unreadNeedsAttention ? "Attention" : "Complete";
            bool metadataIncludesUnreadStatus = false;
            std::wstring automationName{ pane.Title.c_str(), pane.Title.size() };
            if (pane.SessionId != winrt::guid{})
            {
                const auto sessionId = _FormatRichTabSessionId(pane.SessionId);
                if (const auto presentation = _richTabPresentations.find(sessionId);
                    presentation != _richTabPresentations.end() && presentation->second.presentation)
                {
                    const auto& value = *presentation->second.presentation;
                    itemImpl->MetadataText(winrt::hstring{ value.text });
                    itemImpl->MetadataHighlightRanges(TabHeaderControl::BuildMetadataHighlightRanges(value));
                    itemImpl->MetadataEllipsisRanges(TabHeaderControl::BuildMetadataEllipsisRanges(value));
                    itemImpl->MetadataHighlightColor(TerminalApp::TextHighlightColor::None);
                    itemImpl->MetadataVisibility(value.text.empty() ? Visibility::Collapsed : Visibility::Visible);
                    if (!value.accessibilityText.empty())
                    {
                        appendAutomationSegment(automationName, value.accessibilityText);
                    }
                }
                if constexpr (Feature_ProgramStatusProtocol::IsEnabled())
                {
                    if (const auto control = sourcePane ? sourcePane->GetTerminalControl() : nullptr)
                    {
                        const auto snapshot = _ReadProgramStatus(control);
                        auto status = _ProgramPaneStatus(snapshot, control);
                        if (!showLegacyPercent)
                        {
                            itemImpl->ProgressValue(0);
                            itemImpl->IsProgressRingActive(::Microsoft::Terminal::ProgressPresentation::HasVisibleProgress(pane.ProgressState, 0));
                        }
                        if (status.observed || status.SuppressesLegacyBadge())
                        {
                            const auto canonicalOverlay = status.canonicalInput || status.canonicalAttention || status.connectionError || status.canonicalWorking;
                            useLegacyRing = !status.SuppressesLegacyBadge() && !status.nativeLeaseActive && !canonicalOverlay &&
                                            pane.ProgressState != 0;
                            const auto summary = ::Microsoft::Terminal::ProgramStatusPresentation::Reduce(std::span{ &status, 1 });
                            const auto label = _ProgramSummaryText(summary);
                            const auto current = _richTabPresentations.find(sessionId);
                            itemImpl->MetadataText(winrt::hstring{ label });
                            itemImpl->MetadataVisibility(label.empty() ? Visibility::Collapsed : Visibility::Visible);
                            itemImpl->MetadataHighlightRanges(nullptr);
                            itemImpl->MetadataEllipsisRanges(nullptr);
                            itemImpl->MetadataHighlightColor(TerminalApp::TextHighlightColor::None);
                            metadataIncludesUnreadStatus = false;
                            automationName = pane.Title;
                            if (!label.empty())
                            {
                                appendAutomationSegment(automationName, label);
                            }
                            const auto details = _ProgramStatusDetails(snapshot, status, ProgramStatusDetailsSurface::PaneList);
                            if (!details.empty())
                            {
                                itemImpl->ProgramStatusDetails(winrt::hstring{ fmt::format(FMT_COMPILE(L"{}\n{}"), pane.Title, details) });
                            }
                            if (!useLegacyRing && summary.progress)
                            {
                                itemImpl->ProgressState(1);
                                itemImpl->ProgressValue(*summary.progress);
                                itemImpl->IsProgressRingActive(::Microsoft::Terminal::ProgressPresentation::HasVisibleProgress(1, *summary.progress));
                                itemImpl->IsProgressRingIndeterminate(false);
                            }
                            else if (!useLegacyRing && summary.workingPanes != 0)
                            {
                                itemImpl->ProgressState(3);
                                itemImpl->ProgressValue(0);
                                itemImpl->IsProgressRingActive(true);
                                itemImpl->IsProgressRingIndeterminate(true);
                            }
                            else if (!useLegacyRing)
                            {
                                itemImpl->ProgressState(0);
                                itemImpl->ProgressValue(0);
                                itemImpl->IsProgressRingActive(false);
                                itemImpl->IsProgressRingIndeterminate(false);
                            }
                        }
                    }
                }
            }
            if (itemImpl->HasUnreadActivity() && !metadataIncludesUnreadStatus)
            {
                appendAutomationSegment(automationName, _SidebarHistoryStatusText(unreadStatus));
            }
            if (const auto progressText = useLegacyRing ? progressAutomationText(pane, showLegacyPercent) : winrt::hstring{}; !progressText.empty())
            {
                appendAutomationSegment(automationName, std::wstring_view{ progressText.c_str(), progressText.size() });
            }
            // Only delegate the header to a projected row that actually shows the winning ring.
            headerProgressProjectedToPaneRows = headerProgressProjectedToPaneRows ||
                (showHeaderProgress && headerProgressContentId == pane.ContentId && itemImpl->IsProgressRingActive());
            itemImpl->AutomationName(winrt::hstring{ automationName });
            items.emplace_back(std::move(item));
        }
        tabStrip->SetTabPresentation(display, tab->Title(), tab->Icon(), true);
        tabStrip->SetPaneItems(
            display,
            single_threaded_vector<TerminalApp::TabStripPaneItem>(std::move(items)),
            groupPaneCount > 1,
            headerProgressProjectedToPaneRows);
    }

    void TerminalPage::_ActivatePaneFromTabStrip(const TerminalApp::TabStripPaneEventArgs& args)
    {
        if (!args || _changingTabLayout)
        {
            return;
        }

        const auto projectedTab = _GetTabByTabViewItem(args.Tab());
        const auto tab = projectedTab ? _GetTabImpl(projectedTab) : nullptr;
        const auto pane = tab && tab->GetRootPane() ? tab->GetRootPane()->FindPaneByContentId(args.ContentId()) : nullptr;
        if (!tab || !pane || !pane->Id())
        {
            return;
        }

        const auto active = tab->GetActivePane();
        if (tab->IsZoomed() && (!active || active->ContentId() != pane->ContentId()))
        {
            tab->ExitZoom();
        }
        if (winrt::get_abi(_selectedTabItem()) != winrt::get_abi(args.Tab()))
        {
            tab->PreparePaneFocus(pane->Id().value());
            _selectedTabItem(args.Tab());
        }
        tab->FocusPane(pane->Id().value());
        if (const auto content = pane->GetContent())
        {
            content.Focus(WUX::FocusState::Programmatic);
        }
    }

    uint32_t TerminalPage::NumberOfTabs() const
    {
        return _tabs.Size();
    }

    // Method Description:
    // - Called when it is determined that an existing tab or pane should be
    //   attached to our window. content represents a blob of JSON describing
    //   some startup actions for rebuilding the specified panes. They will
    //   include `__content` properties with the GUID of the existing
    //   ControlInteractivity's we should use, rather than starting new ones.
    // - _MakePane is already enlightened to use the ContentId property to
    //   reattach instead of create new content, so this method simply needs to
    //   parse the JSON and pump it into our action handler. Almost the same as
    //   doing something like `wt -w 0 nt`.
    bool TerminalPage::AttachContent(IVector<Settings::Model::ActionAndArgs> args, uint32_t tabIndex, uint64_t transferId)
    {
        if (transferId)
        {
            try
            {
                _CheckpointContentTransfer(ContentTransferStage::BeforeClaim);
                const auto committed = ContentTransfer::Receive(transferId, *this, tabIndex);
                return committed;
            }
            CATCH_LOG()
            ContentTransfer::Expire(transferId);
            return false;
        }
        if (args == nullptr ||
            args.Size() == 0)
        {
            return false;
        }

        const auto& firstAction = args.GetAt(0);
        const bool firstIsSplitPane{ firstAction.Action() == ShortcutAction::SplitPane };

        // `splitPane` allows the user to specify which tab to split. In that
        // case, split specifically the requested pane.
        //
        // If there's not enough tabs, then just turn this pane into a new tab.
        //
        // If the first action is `newTab`, the index is always going to be 0,
        // so don't do anything in that case.
        if (firstIsSplitPane && tabIndex < _tabs.Size())
        {
            _SelectTab(tabIndex);
        }

        for (const auto& action : args)
        {
            if (!_actionDispatch->DoAction(action))
            {
                return false;
            }
        }

        // After handling all the actions, then re-check the tabIndex. We might
        // have been called as a part of a tab drag/drop. In that case, the
        // tabIndex is actually relevant, and we need to move the tab we just
        // made into position.
        if (!firstIsSplitPane && tabIndex != -1)
        {
            // Move the currently active tab to the requested index Use the
            // currently focused tab index, because we don't know if the new tab
            // opened at the end of the list, or adjacent to the previously
            // active tab. This is affected by the user's "newTabPosition"
            // setting.
            if (const auto focusedTabIndex = _GetFocusedTabIndex())
            {
                const auto source = *focusedTabIndex;
                _TryMoveTab(source, tabIndex);
            }
            // else: This shouldn't really be possible, because the tab we _just_ opened should be active.
        }
        return true;
    }

    void TerminalPage::_CheckpointContentTransfer(ContentTransferStage stage, uint64_t contentId)
    {
        if (const auto hook = _contentTransferTestHook)
        {
            hook(stage, contentId, _receivingContentTransfer ? _receivingContentTransfer->actionIndex : 0);
        }
    }

    bool TerminalPage::_AttachTransferredContent(TerminalPage& source,
                                                 const winrt::com_ptr<Tab>& sourceTab,
                                                 const std::shared_ptr<Pane>& sourcePane,
                                                 IVector<ActionAndArgs> actions,
                                                 uint32_t tabIndex)
    {
        THROW_HR_IF(RPC_E_WRONG_THREAD, !Dispatcher().HasThreadAccess() || !source.Dispatcher().HasThreadAccess());
        THROW_HR_IF(E_ILLEGAL_METHOD_CALL, _receivingContentTransfer || !actions || actions.Size() == 0);
        const auto keepAlive = get_strong();
        const auto previouslyFocused = _GetFocusedTab();
        const auto sourceSnapshot = ActionAndArgs::Serialize(actions);
        const auto movingSettings = actions.GetAt(0).Action() == ShortcutAction::OpenSettings;
        if (movingSettings && _settingsTab)
        {
            if (!_SelectTab(*_GetTabIndex(_settingsTab)))
            {
                return false;
            }
            source._RemoveTab(*sourceTab, /*movingAway*/ true);
            return true;
        }
        const auto firstSplit = actions.GetAt(0).Args().try_as<SplitPaneArgs>();
        const auto targetTab = firstSplit && tabIndex < _tabs.Size() ? _GetTabImpl(_tabs.GetAt(tabIndex)) : nullptr;
        auto layoutActionCount = actions.Size();
        if (!firstSplit)
        {
            // Keep navigation used by splits in place, but restore the tab's
            // final focus and zoom only after its hidden panes are restored.
            if (layoutActionCount > 1 && actions.GetAt(layoutActionCount - 1).Action() == ShortcutAction::TogglePaneZoom)
            {
                --layoutActionCount;
            }
            if (layoutActionCount > 1 && actions.GetAt(layoutActionCount - 1).Action() == ShortcutAction::FocusPane)
            {
                --layoutActionCount;
            }
        }
        if (firstSplit)
        {
            actions.SetAt(0, ActionAndArgs{ ShortcutAction::NewTab, NewTabArgs{ firstSplit.ContentArgs() } });
        }
        THROW_HR_IF(E_INVALIDARG, !movingSettings && actions.GetAt(0).Action() != ShortcutAction::NewTab);
        const auto firstArgs = movingSettings ? NewTerminalArgs{ nullptr } :
                                               actions.GetAt(0).Args().as<NewTabArgs>().ContentArgs().as<NewTerminalArgs>();
        ReceivingContentTransfer transfer;
        transfer.sourceTab = sourceTab;
        transfer.restoringKeptTab = _manager.KeptGroupOwner(winrt::guid{ sourceTab->StableId() }) == source;
        const auto sourceStillOwned = [&]() {
            return source._GetTabIndex(*sourceTab).has_value() ||
                   (transfer.restoringKeptTab && _manager.KeptGroupOwner(winrt::guid{ sourceTab->StableId() }) == source);
        };
        transfer.firstContentId = firstArgs ? firstArgs.ContentId() : 0;
        std::vector<TermControl> sourceControls;
        std::vector<winrt::guid> sourcePaneIds;
        sourcePane->WalkTree([&](const auto& pane) {
            if (const auto control = pane->GetTerminalControl())
            {
                sourceControls.push_back(control);
                sourcePaneIds.push_back(pane->GetSessionId());
                if (const auto sessionId = source._FindSessionIdForControl(control); !sessionId.empty())
                {
                    transfer.sessionIds.emplace(sessionId);
                }
            }
        });
        THROW_HR_IF(E_INVALIDARG, sourceControls.empty() && !movingSettings);
        if (targetTab)
        {
            THROW_HR_IF(E_ILLEGAL_METHOD_CALL, *targetTab == _settingsTab);
        }

        _receivingContentTransfer = &transfer;
        auto clearTransfer = wil::scope_exit([&]() noexcept {
            _receivingContentTransfer = nullptr;
            if (_pendingTabLayout)
            {
                try
                {
                    Dispatcher().RunAsync(CoreDispatcherPriority::Low, [weakThis{ get_weak() }]() {
                        if (const auto page = weakThis.get())
                        {
                            page->_ApplyPendingTabLayout();
                        }
                    });
                }
                CATCH_LOG();
            }
        });
        size_t suspended = 0;
        winrt::com_ptr<Tab> destinationTab;
        std::shared_ptr<Pane> incomingRoot;
        std::vector<Json::Value> routingEvents;
        const auto targetActive = targetTab ? targetTab->GetActivePane() : nullptr;
        const auto targetActiveId = targetActive ? targetActive->Id() : std::nullopt;
        const auto targetZoomedPane = targetTab ? targetTab->GetZoomedPane() : nullptr;
        try
        {
            for (const auto& control : sourceControls)
            {
                ++suspended;
                control.SuspendContentTransfer();
            }
            const auto dispatchAction = [&](uint32_t i) {
                // Never let a rejected first action redirect subsequent splits
                // or tab metadata into whichever unrelated tab has focus.
                THROW_HR_IF(E_ABORT, i && (!destinationTab || _GetFocusedTab() != *destinationTab));
                transfer.actionIndex = i;
                THROW_HR_IF(E_ABORT, !_actionDispatch->DoAction(actions.GetAt(i)));
                if (!i)
                {
                    THROW_HR_IF(E_ABORT, transfer.tabs.size() != 1);
                    destinationTab = transfer.tabs.front();
                    THROW_HR_IF(E_ABORT, _GetFocusedTab() != *destinationTab);
                }
                if (_restoringStartupKeptGroups)
                {
                    // Give each newly attached control real layout before the
                    // next split, without suspending the ownership transaction.
                    _tabContent.UpdateLayout();
                }
            };
            for (uint32_t i = 0; i < layoutActionCount; ++i)
            {
                dispatchAction(i);
            }
            for (uint32_t i = layoutActionCount; i < actions.Size(); ++i)
            {
                dispatchAction(i);
            }
            if (targetTab)
            {
                incomingRoot = destinationTab->TakeRootForTransfer();
                _RemoveTab(*destinationTab, /*movingAway*/ true);
                _SelectTab(*_GetTabIndex(*targetTab));
                THROW_HR_IF(E_ABORT, !_SplitPane(targetTab, firstSplit.SplitDirection(), firstSplit.SplitSize(), incomingRoot));
                destinationTab = targetTab;
            }
            else
            {
                if (!firstSplit && sourceTab->IsPinned())
                {
                    _SetTabPinned(destinationTab, true);
                }
                if (tabIndex != -1)
                {
                    _TryMoveTab(*_GetTabIndex(*destinationTab), tabIndex);
                }
            }
            for (const auto& control : sourceControls)
            {
                THROW_HR_IF(E_ABORT, control.TransferState() != Microsoft::Terminal::Control::ContentTransferState::Suspended);
            }
            for (const auto& control : transfer.controls)
            {
                THROW_HR_IF(E_ABORT, control.TransferState() != Microsoft::Terminal::Control::ContentTransferState::Prepared);
            }
            THROW_HR_IF(E_ABORT, !sourceStillOwned() || !_GetTabIndex(*destinationTab));
            auto currentSource = firstSplit ? _buildPaneTransferActions(sourcePane) :
                                              sourceTab->BuildStartupActions(BuildStartupKind::Content);
            THROW_HR_IF(E_ABORT, ActionAndArgs::Serialize(winrt::single_threaded_vector<ActionAndArgs>(std::move(currentSource))) != sourceSnapshot);
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION();
            // Every receiver control is borrowed until commit, including a
            // control whose pane or tab construction failed partway through.
            for (const auto& control : transfer.controls)
            {
                try
                {
                    control.Detach();
                    control.Close();
                }
                CATCH_LOG()
            }
            if (incomingRoot && targetTab)
            {
                try
                {
                    targetTab->DetachPane(incomingRoot);
                    if (targetActiveId)
                    {
                        targetTab->FocusPane(*targetActiveId);
                    }
                    if (targetZoomedPane && targetTab->GetZoomedPane() != targetZoomedPane)
                    {
                    }
                }
                CATCH_LOG()
            }
            for (const auto& tab : transfer.tabs)
            {
                try
                {
                    _RemoveTab(*tab, /*movingAway*/ true);
                }
                CATCH_LOG()
            }
            for (size_t i = 0; i < suspended; ++i)
            {
                try
                {
                    if (sourceControls[i].ResumeContentTransfer())
                    {
                        sourceControls[i].WindowVisibilityChanged(!transfer.restoringKeptTab && source._visible);
                    }
                }
                CATCH_LOG()
            }
            if (const auto index = _GetTabIndex(previouslyFocused))
            {
                _SelectTab(*index);
            }
            try
            {
                if (sourceTab->IsFocused())
                {
                }
                source._RefreshTabUnreadActivity(*sourceTab);
            }
            CATCH_LOG()
            return false;
        }
        for (const auto& control : transfer.controls)
        {
            control.CommitContentTransfer();
        }
        for (const auto& control : sourceControls)
        {
            control.CommitContentDetach();
        }
        if (!firstSplit)
        {
            destinationTab->CopyKeepRunningState(*sourceTab);
        }
        if (&source != this)
        {
            const auto moveBindings = [&](auto& sourceBindings, auto& destinationBindings) {
                for (const auto& paneId : sourcePaneIds)
                {
                    if (const auto binding = sourceBindings.find(paneId); binding != sourceBindings.end())
                    {
                        destinationBindings.insert_or_assign(paneId, binding->second);
                        sourceBindings.erase(binding);
                    }
                }
            };
            moveBindings(source._pendingRestoredSessionBindings, _pendingRestoredSessionBindings);
            moveBindings(source._richTabEndedSessionByPaneId, _richTabEndedSessionByPaneId);
        }
        try
        {
            if (sourceTab->GetRootPane() == sourcePane)
            {
                source._RemoveTab(*sourceTab, /*movingAway*/ true);
            }
            else
            {
                const auto detached = sourceTab->DetachPane(sourcePane);
                THROW_HR_IF(E_UNEXPECTED, !detached);
                detached->Shutdown();
            }
        }
        CATCH_LOG()
        for (const auto& sessionId : transfer.sessionIds)
        {
            _panesWithEmittedTerminalEndState.erase(sessionId);
        }
        clearTransfer.reset();
        // Ownership is committed. Notification errors must not report a
        // rollback; the source alias remains available for helper rekey retry.
        for (const auto& params : routingEvents)
        {
            try
            {
                _RaiseProtocolEvent("tab_renamed", params);
            }
            CATCH_LOG()
        }
        transfer.publication->store(true, std::memory_order_release);
        for (const auto& paneId : sourcePaneIds)
        {
            try
            {
                winrt::get_self<implementation::ContentManager>(_manager)->NotifyPaneWindowChanged(paneId, _WindowProperties.WindowId());
            }
            CATCH_LOG()
        }
        try
        {
        }
        CATCH_LOG()
        for (auto& initializeDeferred : transfer.afterCommit)
        {
            try
            {
                const auto dispatcher = winrt::Windows::System::DispatcherQueue::GetForCurrentThread();
                if (!dispatcher || !dispatcher.TryEnqueue(winrt::Windows::System::DispatcherQueuePriority::Low, std::move(initializeDeferred)))
                {
                }
            }
            CATCH_LOG()
        }
        try
        {
            // Focus events during preparation cannot mark borrowed content read.
            if (destinationTab->IsFocused())
            {
            }
            _RefreshTabUnreadActivity(*destinationTab);
        }
        CATCH_LOG()
        return true;
    }

    // Method Description:
    // - Split the focused pane of the given tab, either horizontally or vertically, and place the
    //   given pane accordingly
    // Arguments:
    // - tab: The tab that is going to be split.
    // - newPane: the pane to add to our tree of panes
    // - splitDirection: one value from the TerminalApp::SplitDirection enum, indicating how the
    //   new pane should be split from its parent.
    // - splitSize: the size of the split
    bool TerminalPage::_SplitPane(const winrt::com_ptr<Tab>& tab,
                                  const SplitDirection splitDirection,
                                  const float splitSize,
                                  std::shared_ptr<Pane> newPane,
                                  bool focusNewPane)
    {
        if (!newPane)
        {
            return false;
        }
        auto closeUnattached = wil::scope_exit([&]() noexcept {
            if (newPane)
            {
                try
                {
                    newPane->Shutdown();
                }
                CATCH_LOG()
            }
        });
        auto activeTab = tab;
        // Clever hack for a crash in startup, with multiple sub-commands. Say
        // you have the following commandline:
        //
        //   wtd nt -p "elevated cmd" ; sp -p "elevated cmd" ; sp -p "Command Prompt"
        //
        // Where "elevated cmd" is an elevated profile.
        //
        // In that scenario, we won't dump off the commandline immediately to an
        // elevated window, because it's got the final unelevated split in it.
        // However, when we get to that command, there won't be a tab yet. So
        // we'd crash right about here.
        //
        // Instead, let's just promote this first split to be a tab instead.
        // Crash avoided, and we don't need to worry about inserting a new-tab
        // command in at the start.
        if (!tab)
        {
            if (_tabs.Size() == 0)
            {
                _CreateNewTabFromPane(newPane);
                closeUnattached.release();
                return true;
            }
            else
            {
                activeTab = _GetFocusedTabImpl();
            }
        }

        // For now, prevent splitting the _settingsTab. We can always revisit this later.
        if (*activeTab == _settingsTab)
        {
            return false;
        }

        std::optional<uint32_t> previousFocus;
        auto restoreFocus = wil::scope_exit([&]() {
            if (previousFocus)
            {
                activeTab->FocusPane(*previousFocus);
            }
        });
        const auto contentWidth = static_cast<float>(_tabContent.ActualWidth());
        const auto contentHeight = static_cast<float>(_tabContent.ActualHeight());
        // A tab created moments ago in the same synchronous batch (a persisted
        // layout restore, a multi-pane tab dropped in from another window) has
        // not been measured yet. Falling back to the window's own size keeps the
        // split from being silently dropped for want of a layout pass.
        const winrt::Windows::Foundation::Size availableSpace{
            contentWidth > 0 ? contentWidth : static_cast<float>(ActualWidth()),
            contentHeight > 0 ? contentHeight : static_cast<float>(ActualHeight())
        };

        const auto realSplitType = activeTab->PreCalculateCanSplit(splitDirection, splitSize, availableSpace);
        if (!realSplitType)
        {
            return false;
        }

        if (activeTab->IsZoomed())
        {
            if (activeTab == _GetFocusedTabImpl())
            {
                _tabContent.Children().Clear();
            }
            activeTab->ExitZoom();
        }
        if (_receivingContentTransfer)
        {
            const auto control = newPane->GetTerminalControl();
            _CheckpointContentTransfer(ContentTransferStage::BeforeSplitInsertion, control ? control.ContentId() : 0);
        }
        auto [original, newGuy] = activeTab->SplitPane(*realSplitType, splitSize, newPane);
        if (focusNewPane)
        {
            restoreFocus.release();
        }
        else if (previousFocus && original->Id())
        {
            // Splitting replaces the source leaf and selects the new pane.
            // Restore the original source before refocusing its assistant.
            activeTab->PreparePaneFocus(*original->Id());
        }
        closeUnattached.release();
        _NotifyRestoredSessionBindings(activeTab);
        // After GH#6586, the control will no longer focus itself
        // automatically when it's finished being laid out. Manually focus
        // the control here instead.
        if (focusNewPane && _startupState == StartupState::Initialized)
        {
            if (const auto& content{ newGuy->GetContent() })
            {
                content.Focus(FocusState::Programmatic);
            }
        }
        return true;
    }

    // Method Description:
    // - Switches the split orientation of the currently focused pane.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::_ToggleSplitOrientation()
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            _UnZoomIfNeeded();
            tabImpl->ToggleSplitOrientation();
        }
    }

    // Method Description:
    // - Attempt to move a separator between panes, as to resize each child on
    //   either size of the separator. See Pane::ResizePane for details.
    // - Moves a separator on the currently focused tab.
    // Arguments:
    // - direction: The direction to move the separator in.
    // Return Value:
    // - whether a pane was resized
    bool TerminalPage::_ResizePane(const ResizeDirection& direction)
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            _UnZoomIfNeeded();
            return tabImpl->ResizePane(direction);
        }
        return false;
    }

    // Method Description:
    // - Move the viewport of the terminal of the currently focused tab up or
    //      down a page. The page length will be dependent on the terminal view height.
    // Arguments:
    // - scrollDirection: ScrollUp will move the viewport up, ScrollDown will move the viewport down
    void TerminalPage::_ScrollPage(ScrollDirection scrollDirection)
    {
        // Do nothing if for some reason, there's no terminal tab in focus. We don't want to crash.
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            if (const auto& control{ _GetActiveControl() })
            {
                const auto termHeight = control.ViewHeight();
                auto scrollDelta = _ComputeScrollDelta(scrollDirection, termHeight);
                tabImpl->Scroll(scrollDelta);
            }
        }
    }

    void TerminalPage::_ScrollToBufferEdge(ScrollDirection scrollDirection)
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            auto scrollDelta = _ComputeScrollDelta(scrollDirection, INT_MAX);
            tabImpl->Scroll(scrollDelta);
        }
    }

    // Method Description:
    // - Gets the title of the currently focused terminal control. If there
    //   isn't a control selected for any reason, returns "Terminal"
    // Arguments:
    // - <none>
    // Return Value:
    // - the title of the focused control if there is one, else "Terminal"
    hstring TerminalPage::Title()
    {
        if (_settings.GlobalSettings().ShowTitleInTitlebar())
        {
            if (const auto tab{ _GetFocusedTab() })
            {
                return tab.Title();
            }
        }
        return { L"Terminal" };
    }

    // Method Description:
    // - Handles the special case of providing a text override for the UI shortcut due to VK_OEM issue.
    //      Looks at the flags from the KeyChord modifiers and provides a concatenated string value of all
    //      in the same order that XAML would put them as well.
    // Return Value:
    // - a string representation of the key modifiers for the shortcut
    //NOTE: This needs to be localized with https://github.com/microsoft/terminal/issues/794 if XAML framework issue not resolved before then
    static std::wstring _FormatOverrideShortcutText(VirtualKeyModifiers modifiers)
    {
        std::wstring buffer{ L"" };

        if (WI_IsFlagSet(modifiers, VirtualKeyModifiers::Control))
        {
            buffer += L"Ctrl+";
        }

        if (WI_IsFlagSet(modifiers, VirtualKeyModifiers::Shift))
        {
            buffer += L"Shift+";
        }

        if (WI_IsFlagSet(modifiers, VirtualKeyModifiers::Menu))
        {
            buffer += L"Alt+";
        }

        if (WI_IsFlagSet(modifiers, VirtualKeyModifiers::Windows))
        {
            buffer += L"Win+";
        }

        return buffer;
    }

    // Method Description:
    // - Takes a MenuFlyoutItem and a corresponding KeyChord value and creates the accelerator for UI display.
    //   Takes into account a special case for an error condition for a comma
    // Arguments:
    // - MenuFlyoutItem that will be displayed, and a KeyChord to map an accelerator
    void TerminalPage::_SetAcceleratorForMenuItem(WUX::Controls::MenuFlyoutItem& menuItem,
                                                  const KeyChord& keyChord)
    {
#ifdef DEP_MICROSOFT_UI_XAML_708_FIXED
        // work around https://github.com/microsoft/microsoft-ui-xaml/issues/708 in case of VK_OEM_COMMA
        if (keyChord.Vkey() != VK_OEM_COMMA)
        {
            // use the XAML shortcut to give us the automatic capabilities
            auto menuShortcut = Windows::UI::Xaml::Input::KeyboardAccelerator{};

            // TODO: Modify this when https://github.com/microsoft/terminal/issues/877 is resolved
            menuShortcut.Key(static_cast<Windows::System::VirtualKey>(keyChord.Vkey()));

            // add the modifiers to the shortcut
            menuShortcut.Modifiers(keyChord.Modifiers());

            // add to the menu
            menuItem.KeyboardAccelerators().Append(menuShortcut);
        }
        else // we've got a comma, so need to just use the alternate method
#endif
        {
            // extract the modifier and key to a nice format
            auto overrideString = _FormatOverrideShortcutText(keyChord.Modifiers());
            auto mappedCh = MapVirtualKeyW(keyChord.Vkey(), MAPVK_VK_TO_CHAR);
            if (mappedCh != 0)
            {
                menuItem.KeyboardAcceleratorTextOverride(overrideString + gsl::narrow_cast<wchar_t>(mappedCh));
            }
        }
    }

    // Method Description:
    // - Calculates the appropriate size to snap to in the given direction, for
    //   the given dimension. If the global setting `snapToGridOnResize` is set
    //   to `false`, this will just immediately return the provided dimension,
    //   effectively disabling snapping.
    // - See Pane::CalcSnappedDimension
    float TerminalPage::CalcSnappedDimension(const bool widthOrHeight, const float dimension) const
    {
        if (_settings && _settings.GlobalSettings().SnapToGridOnResize())
        {
            if (const auto tabImpl{ _GetFocusedTabImpl() })
            {
                return tabImpl->CalcSnappedDimension(widthOrHeight, dimension);
            }
        }
        return dimension;
    }

    // Function Description:
    // - This function is called when the `TermControl` requests that we send
    //   it the clipboard's content.
    // - Retrieves the data from the Windows Clipboard and converts it to text.
    // - Shows warnings if the clipboard is too big or contains multiple lines
    //   of text.
    // - Sends the text back to the TermControl through the event's
    //   `HandleClipboardData` member function.
    // - Does some of this in a background thread, as to not hang/crash the UI thread.
    // Arguments:
    // - eventArgs: the PasteFromClipboard event sent from the TermControl
    safe_void_coroutine TerminalPage::_PasteFromClipboardHandler(const IInspectable sender, const PasteFromClipboardEventArgs eventArgs)
    try
    {
        // The old Win32 clipboard API as used below is somewhere in the order of 300-1000x faster than
        // the WinRT one on average, depending on CPU load. Don't use the WinRT clipboard API if you can.
        const auto weakThis = get_weak();
        const auto dispatcher = Dispatcher();
        const auto globalSettings = _settings.GlobalSettings();
        const auto bracketedPaste = eventArgs.BracketedPasteEnabled();
        const auto sourceId = sender.try_as<ControlInteractivity>().Id();
        if (const auto tab{ _GetFocusedTabImpl() })
        {
            if (const auto root{ tab->GetRootPane() })
            {
                const auto sourcePane = root->WalkTree([&](const std::shared_ptr<Pane>& pane) -> std::shared_ptr<Pane> {
                    if (const auto control{ pane->GetTerminalControl() })
                    {
                        if (control.ContentId() == sourceId)
                        {
                            return pane;
                        }
                    }
                    return nullptr;
                });
                if (sourcePane)
                {
                }
            }
        }
        // GetClipboardData might block for up to 30s for delay-rendered contents.
        co_await winrt::resume_background();

        winrt::hstring text;
        if (const auto clipboard = clipboard::open(nullptr))
        {
            text = clipboard::read();
        }

        if (!bracketedPaste && globalSettings.TrimPaste())
        {
            text = winrt::hstring{ Utils::TrimPaste(text) };
        }

        // LOAD BEARING: Send an empty bracketed paste even if the clipboard was empty.
        // Bracketed Paste provides an application a way to know whether the
        // user pasted, even if there was no applicable content on it. This
        // behavior is observed in GNOME Terminal, among others.
        if (!bracketedPaste && text.empty())
        {
            co_return;
        }

        bool warnMultiLine = false;
        switch (globalSettings.WarnAboutMultiLinePaste())
        {
        case WarnAboutMultiLinePaste::Automatic:
            // NOTE that this is unsafe, because a shell that doesn't support bracketed paste
            // will allow an attacker to enable the mode, not realize that, and then accept
            // the paste as if it was a series of legitimate commands. See GH#13014.
            warnMultiLine = !bracketedPaste;
            break;
        case WarnAboutMultiLinePaste::Always:
            warnMultiLine = true;
            break;
        default:
            warnMultiLine = false;
            break;
        }

        if (warnMultiLine)
        {
            const std::wstring_view view{ text };
            warnMultiLine = view.find_first_of(L"\r\n") != std::wstring_view::npos;
        }

        constexpr std::size_t minimumSizeForWarning = 1024 * 5; // 5 KiB
        const auto warnLargeText = text.size() > minimumSizeForWarning && globalSettings.WarnAboutLargePaste();

        if (warnMultiLine || warnLargeText)
        {
            co_await wil::resume_foreground(dispatcher);

            if (const auto strongThis = weakThis.get())
            {
                // We have to initialize the dialog here to be able to change the text of the text block within it
                std::ignore = FindName(L"MultiLinePasteDialog");

                // WinUI absolutely cannot deal with large amounts of text (at least O(n), possibly O(n^2),
                // so we limit the string length here and add an ellipsis if necessary.
                auto clipboardText = text;
                if (clipboardText.size() > 1024)
                {
                    const std::wstring_view view{ text };
                    // Make sure we don't cut in the middle of a surrogate pair
                    const auto len = til::utf16_iterate_prev(view, 512);
                    clipboardText = til::hstring_format(FMT_COMPILE(L"{}\n…"), view.substr(0, len));
                }

                ClipboardText().Text(std::move(clipboardText));

                // The vertical offset on the scrollbar does not reset automatically, so reset it manually
                ClipboardContentScrollViewer().ScrollToVerticalOffset(0);

                auto warningResult = ContentDialogResult::Primary;
                if (warnMultiLine)
                {
                    warningResult = co_await _ShowMultiLinePasteWarningDialog();
                }
                else if (warnLargeText)
                {
                    warningResult = co_await _ShowLargePasteWarningDialog();
                }

                // Clear the clipboard text so it doesn't lie around in memory
                ClipboardText().Text({});

                if (warningResult != ContentDialogResult::Primary)
                {
                    // user rejected the paste
                    co_return;
                }
            }

            co_await winrt::resume_background();
        }

        // This will end up calling ConptyConnection::WriteInput which calls WriteFile which may block for
        // an indefinite amount of time. Avoid freezes and deadlocks by running this on a background thread.
        assert(!dispatcher.HasThreadAccess());
        eventArgs.HandleClipboardData(text);

        // GH#18821: If broadcast input is active, paste the same text into all other
        // panes on the tab. We do this here (rather than re-reading the
        // clipboard per-pane) so that only one paste warning is shown.
        co_await wil::resume_foreground(dispatcher);
        if (const auto strongThis = weakThis.get())
        {
            if (const auto& tab{ strongThis->_GetFocusedTabImpl() })
            {
                if (tab->TabStatus().IsInputBroadcastActive())
                {
                    tab->GetRootPane()->WalkTree([&](auto&& pane) {
                        if (const auto control = pane->GetTerminalControl())
                        {
                            if (control.ContentId() != sourceId && !control.ReadOnly())
                            {
                                control.RawWriteString(text);
                            }
                        }
                    });
                }
            }
        }
    }
    CATCH_LOG();

    safe_void_coroutine TerminalPage::_OpenHyperlinkHandler(const IInspectable /*sender*/, const Microsoft::Terminal::Control::OpenHyperlinkEventArgs eventArgs)
    {
        try
        {
            auto uriString{ eventArgs.Uri() };
            auto parsed = winrt::Windows::Foundation::Uri(uriString);
            if (_IsUriSupported(parsed))
            {
                bool shouldLaunch{ _IsUriConsideredSomewhatSafe(parsed) };

                if (!shouldLaunch)
                {
                    if (auto presenter{ _dialogPresenter.get() })
                    {
                        // FindName needs to be called first to actually load the xaml object
                        auto unopenedUriDialog = FindName(L"UriErrorDialog").try_as<WUX::Controls::ContentDialog>();

                        // Insert the reason and the URI
                        unopenedUriDialog.SecondaryButtonText(RS_(L"UnsafeUrlConfirmAllowAction"));
                        CouldNotOpenUriReason().Text(RS_(L"UnsafeUrlConfirmText"));
                        UnopenedUri().Text(uriString);

                        // Show the dialog
                        auto result = co_await presenter.ShowDialog(unopenedUriDialog);
                        shouldLaunch = result == ContentDialogResult::Secondary;
                    }
                }

                if (shouldLaunch)
                {
                    ShellExecuteW(nullptr, L"open", uriString.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
            }
            else
            {
                _ShowCouldNotOpenDialog(RS_(L"UnsupportedSchemeText"), uriString);
            }
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION();
            _ShowCouldNotOpenDialog(RS_(L"InvalidUriText"), eventArgs.Uri());
        }
    }

    // Method Description:
    // - Opens up a dialog box explaining why we could not open a URI
    // Arguments:
    // - The reason (unsupported scheme, invalid uri, potentially more in the future)
    // - The uri
    void TerminalPage::_ShowCouldNotOpenDialog(winrt::hstring reason, winrt::hstring uri)
    {
        if (auto presenter{ _dialogPresenter.get() })
        {
            // FindName needs to be called first to actually load the xaml object
            auto unopenedUriDialog = FindName(L"UriErrorDialog").try_as<WUX::Controls::ContentDialog>();

            // Insert the reason and the URI
            unopenedUriDialog.SecondaryButtonText({});
            CouldNotOpenUriReason().Text(reason);
            UnopenedUri().Text(uri);

            // Show the dialog
            presenter.ShowDialog(unopenedUriDialog);
        }
    }

    // Method Description:
    // - Determines if the given URI is currently supported
    // Arguments:
    // - The parsed URI
    // Return value:
    // - True if we support it, false otherwise
    bool TerminalPage::_IsUriSupported(const winrt::Windows::Foundation::Uri& parsedUri)
    {
        if (parsedUri.SchemeName() == L"http" || parsedUri.SchemeName() == L"https")
        {
            return true;
        }
        if (parsedUri.SchemeName() == L"file")
        {
            const auto host = parsedUri.Host();
            // If no hostname was provided or if the hostname was "localhost", Host() will return an empty string
            // and we allow it
            if (host == L"")
            {
                return true;
            }

            // GH#10188: WSL paths are okay. We'll let those through.
            if (host == L"wsl$" || host == L"wsl.localhost")
            {
                return true;
            }

            // TODO: by the OSC 8 spec, if a hostname (other than localhost) is provided, we _should_ be
            // comparing that value against what is returned by GetComputerNameExW and making sure they match.
            // However, ShellExecute does not seem to be happy with file URIs of the form
            //          file://{hostname}/path/to/file.ext
            // and so while we could do the hostname matching, we do not know how to actually open the URI
            // if its given in that form. So for now we ignore all hostnames other than localhost
            return false;
        }

        // In this case, the app manually output a URI other than file:// or
        // http(s)://. We'll trust the user knows what they're doing when
        // clicking on those sorts of links.
        // See discussion in GH#7562 for more details.
        return true;
    }

    bool TerminalPage::_IsUriConsideredSomewhatSafe(const winrt::Windows::Foundation::Uri& parsedUri) const
    {
        const auto& schemeName = parsedUri.SchemeName();

        if (schemeName == L"http" || schemeName == L"https")
        {
            return true;
        }
        if (schemeName == L"file")
        {
            static const auto pathext{ wil::TryGetEnvironmentVariableW<std::wstring>(L"PATHEXT") };
            const auto filename = parsedUri.Path();
            for (const auto& e : til::split_iterator{ std::wstring_view{ pathext }, L';' })
            {
                if (til::ends_with_insensitive_ascii(filename, e))
                {
                    return false;
                }
            }

            return true;
        }
        if (const auto& safeSchemes = _settings.GlobalSettings().SafeUriSchemes())
        {
            for (const auto& scheme : safeSchemes)
            {
                if (til::equals_insensitive_ascii(schemeName, scheme))
                {
                    return true;
                }
            }
        }

        return false;
    }

    // Important! Don't take this eventArgs by reference, we need to extend the
    // lifetime of it to the other side of the co_await!
    safe_void_coroutine TerminalPage::_ControlNoticeRaisedHandler(const IInspectable /*sender*/,
                                                                  const Microsoft::Terminal::Control::NoticeEventArgs eventArgs)
    {
        auto weakThis = get_weak();
        co_await wil::resume_foreground(Dispatcher());
        if (auto page = weakThis.get())
        {
            auto message = eventArgs.Message();

            winrt::hstring title;

            switch (eventArgs.Level())
            {
            case NoticeLevel::Debug:
                title = RS_(L"NoticeDebug"); //\xebe8
                break;
            case NoticeLevel::Info:
                title = RS_(L"NoticeInfo"); // \xe946
                break;
            case NoticeLevel::Warning:
                title = RS_(L"NoticeWarning"); //\xe7ba
                break;
            case NoticeLevel::Error:
                title = RS_(L"NoticeError"); //\xe783
                break;
            }

            page->_ShowControlNoticeDialog(title, message);
        }
    }

    void TerminalPage::_ShowControlNoticeDialog(const winrt::hstring& title, const winrt::hstring& message)
    {
        if (auto presenter{ _dialogPresenter.get() })
        {
            // FindName needs to be called first to actually load the xaml object
            auto controlNoticeDialog = FindName(L"ControlNoticeDialog").try_as<WUX::Controls::ContentDialog>();

            ControlNoticeDialog().Title(winrt::box_value(title));

            // Insert the message
            NoticeMessage().Text(message);

            // Show the dialog
            presenter.ShowDialog(controlNoticeDialog);
        }
    }

    // Method Description:
    // - Copy text from the focused terminal to the Windows Clipboard
    // Arguments:
    // - dismissSelection: if not enabled, copying text doesn't dismiss the selection
    // - singleLine: if enabled, copy contents as a single line of text
    // - withControlSequences: if enabled, the copied plain text contains color/style ANSI escape codes from the selection
    // - formats: dictate which formats need to be copied
    // Return Value:
    // - true iff we we able to copy text (if a selection was active)
    bool TerminalPage::_CopyText(const bool dismissSelection, const bool singleLine, const bool withControlSequences, const CopyFormat formats)
    {
        if (const auto& control{ _GetActiveControl() })
        {
            return control.CopySelectionToClipboard(dismissSelection, singleLine, withControlSequences, formats);
        }
        return false;
    }

    // Method Description:
    // - Send an event (which will be caught by AppHost) to set the progress indicator on the taskbar
    // Arguments:
    // - sender (not used)
    // - eventArgs: the arguments specifying how to set the progress indicator
    safe_void_coroutine TerminalPage::_SetTaskbarProgressHandler(const IInspectable /*sender*/, const IInspectable /*eventArgs*/)
    {
        const auto weak = get_weak();
        co_await wil::resume_foreground(Dispatcher());
        if (const auto strong = weak.get())
        {
            SetTaskbarProgress.raise(*this, nullptr);
        }
    }

    // Method Description:
    // - Send an event (which will be caught by AppHost) to change the show window state of the entire hosting window
    // Arguments:
    // - sender (not used)
    // - args: the arguments specifying how to set the display status to ShowWindow for our window handle
    void TerminalPage::_ShowWindowChangedHandler(const IInspectable /*sender*/, const Microsoft::Terminal::Control::ShowWindowArgs args)
    {
        ShowWindowChanged.raise(*this, args);
    }

    Windows::Foundation::IAsyncOperation<IVectorView<MatchResult>> TerminalPage::_FindPackageAsync(hstring query)
    {
        const PackageManager packageManager = WindowsPackageManagerFactory::CreatePackageManager();
        PackageCatalogReference catalogRef{
            packageManager.GetPredefinedPackageCatalog(PredefinedPackageCatalog::OpenWindowsCatalog)
        };
        catalogRef.PackageCatalogBackgroundUpdateInterval(std::chrono::hours(24));

        ConnectResult connectResult{ nullptr };
        for (int retries = 0;;)
        {
            connectResult = catalogRef.Connect();
            if (connectResult.Status() == ConnectResultStatus::Ok)
            {
                break;
            }

            if (++retries == 3)
            {
                co_return nullptr;
            }
        }

        PackageCatalog catalog = connectResult.PackageCatalog();
        PackageMatchFilter filter = WindowsPackageManagerFactory::CreatePackageMatchFilter();
        filter.Value(query);
        filter.Field(PackageMatchField::Command);
        filter.Option(PackageFieldMatchOption::Equals);

        FindPackagesOptions options = WindowsPackageManagerFactory::CreateFindPackagesOptions();
        options.Filters().Append(filter);
        options.ResultLimit(20);

        const auto result = co_await catalog.FindPackagesAsync(options);
        const IVectorView<MatchResult> pkgList = result.Matches();
        co_return pkgList;
    }

    Windows::Foundation::IAsyncAction TerminalPage::_SearchMissingCommandHandler(const IInspectable /*sender*/, const Microsoft::Terminal::Control::SearchMissingCommandEventArgs args)
    {
        if (!Feature_QuickFix::IsEnabled())
        {
            co_return;
        }

        const auto weak = get_weak();
        const auto dispatcher = Dispatcher();

        // All of the code until resume_foreground is static and
        // doesn't touch `this`, so we don't need weak/strong_ref.
        co_await winrt::resume_background();

        // no packages were found, nothing to suggest
        const auto pkgList = co_await _FindPackageAsync(args.MissingCommand());
        if (!pkgList || pkgList.Size() == 0)
        {
            co_return;
        }

        std::vector<hstring> suggestions;
        suggestions.reserve(pkgList.Size());
        for (const auto& pkg : pkgList)
        {
            // --id and --source ensure we don't collide with another package catalog
            suggestions.emplace_back(fmt::format(FMT_COMPILE(L"winget install --id {} -s winget"), pkg.CatalogPackage().Id()));
        }

        co_await wil::resume_foreground(dispatcher);
        const auto strong = weak.get();
        if (!strong)
        {
            co_return;
        }

        auto term = _GetActiveControl();
        if (!term)
        {
            co_return;
        }
        term.UpdateWinGetSuggestions(single_threaded_vector<hstring>(std::move(suggestions)));
        term.RefreshQuickFixMenu();
    }

    void TerminalPage::_WindowSizeChanged(const IInspectable sender, const Microsoft::Terminal::Control::WindowSizeChangedEventArgs args)
    {
        // Raise if:
        // - Not in quake mode
        // - Not in fullscreen
        // - Only one tab exists
        // - Only one pane exists
        // else:
        // - Reset conpty to its original size back
        if (!WindowProperties().IsQuakeWindow() && !Fullscreen() &&
            NumberOfTabs() == 1 && _GetFocusedTabImpl()->GetLeafPaneCount() == 1)
        {
            WindowSizeChanged.raise(*this, args);
        }
        else if (const auto& control{ sender.try_as<TermControl>() })
        {
            const auto& connection = control.Connection();

            if (const auto& conpty{ connection.try_as<TerminalConnection::ConptyConnection>() })
            {
                conpty.ResetSize();
            }
        }
    }

    void TerminalPage::_copyToClipboard(const IInspectable, const WriteToClipboardEventArgs args) const
    {
        if (const auto clipboard = clipboard::open(_hostingHwnd.value_or(nullptr)))
        {
            const auto plain = args.Plain();
            const auto html = args.Html();
            const auto rtf = args.Rtf();

            clipboard::write(
                { plain.data(), plain.size() },
                { reinterpret_cast<const char*>(html.data()), html.size() },
                { reinterpret_cast<const char*>(rtf.data()), rtf.size() });
        }
    }

    // Method Description:
    // - Paste text from the Windows Clipboard to the focused terminal
    void TerminalPage::_PasteText()
    {
        if (const auto& control{ _GetActiveControl() })
        {
            control.PasteTextFromClipboard();
        }
    }

    // Function Description:
    // - Called when the settings button is clicked. ShellExecutes the settings
    //   file, as to open it in the default editor for .json files. Does this in
    //   a background thread, as to not hang/crash the UI thread.
    safe_void_coroutine TerminalPage::_LaunchSettings(const SettingsTarget target)
    {
        if (target == SettingsTarget::SettingsUI)
        {
            OpenSettingsUI();
        }
        else
        {
            // This will switch the execution of the function to a background (not
            // UI) thread. This is IMPORTANT, because the Windows.Storage API's
            // (used for retrieving the path to the file) will crash on the UI
            // thread, because the main thread is a STA.
            //
            // NOTE: All remaining code of this function doesn't touch `this`, so we don't need weak/strong_ref.
            // NOTE NOTE: Don't touch `this` when you make changes here.
            co_await winrt::resume_background();

            auto openFile = [](const auto& filePath) {
                HINSTANCE res = ShellExecute(nullptr, nullptr, filePath.c_str(), nullptr, nullptr, SW_SHOW);
                if (static_cast<int>(reinterpret_cast<uintptr_t>(res)) <= 32)
                {
                    ShellExecute(nullptr, nullptr, L"notepad", filePath.c_str(), nullptr, SW_SHOW);
                }
            };

            auto openFolder = [](const auto& filePath) {
                HINSTANCE res = ShellExecute(nullptr, nullptr, filePath.c_str(), nullptr, nullptr, SW_SHOW);
                if (static_cast<int>(reinterpret_cast<uintptr_t>(res)) <= 32)
                {
                    ShellExecute(nullptr, nullptr, L"open", filePath.c_str(), nullptr, SW_SHOW);
                }
            };

            switch (target)
            {
            case SettingsTarget::DefaultsFile:
                openFile(CascadiaSettings::DefaultSettingsPath());
                break;
            case SettingsTarget::SettingsFile:
                openFile(CascadiaSettings::SettingsPath());
                break;
            case SettingsTarget::Directory:
                openFolder(CascadiaSettings::SettingsDirectory());
                break;
            case SettingsTarget::AllFiles:
                openFile(CascadiaSettings::DefaultSettingsPath());
                openFile(CascadiaSettings::SettingsPath());
                break;
            }
        }
    }

    // Method Description:
    // - Responds to the TabView control's Tab Closing event by removing
    //      the indicated tab from the set and focusing another one.
    //      The event is cancelled so App maintains control over the
    //      items in the tabview.
    // Arguments:
    // - sender: the control that originated this event
    // - eventArgs: the event's constituent arguments
    void TerminalPage::_OnTabCloseRequested(const IInspectable& sender, const MUX::Controls::TabViewTabCloseRequestedEventArgs& eventArgs)
    {
        if (_changingTabLayout || !_IsActiveTabControl(sender))
        {
            return;
        }
        _HandleTabCloseRequestedCore(eventArgs.Tab());
    }

    // Spec A §4.2: TabStrip's TabCloseRequested uses custom args (TabStripCloseRequestedEventArgs).
    // Both wrappers unpack the TabViewItem and dispatch to the shared core.
    void TerminalPage::_OnTabStripCloseRequested(const IInspectable& sender, const TerminalApp::TabStripCloseRequestedEventArgs& eventArgs)
    {
        if (_changingTabLayout || !_IsActiveTabControl(sender))
        {
            return;
        }
        _HandleTabCloseRequestedCore(eventArgs.Tab());
    }

    void TerminalPage::_HandleTabCloseRequestedCore(const MUX::Controls::TabViewItem& tabViewItem)
    {
        if (auto tab{ _GetTabByTabViewItem(tabViewItem) })
        {
            _HandleCloseTabRequested(tab);
        }
    }
    TermControl TerminalPage::_AttachControlToContent(const uint64_t& contentId, const NewTerminalArgs& /*newTerminalArgs*/)
    {
        // Kept content can only be borrowed by the group restore transaction.
        THROW_HR_IF(E_ILLEGAL_METHOD_CALL, _manager.IsKeptContent(contentId) && (!_receivingContentTransfer || !_receivingContentTransfer->restoringKeptTab));
        if (const auto& content{ _manager.TryLookupCore(contentId) })
        {
            const auto rawControl = _receivingContentTransfer ?
                                        TermControl::PrepareControlByAttachingContent(content) :
                                        TermControl::NewControlByAttachingContent(content);

            auto closeOnSetupFailure = wil::scope_exit([&]() noexcept {
                try
                {
                    rawControl.Close();
                }
                CATCH_LOG();
            });
            if (_receivingContentTransfer)
            {
                _receivingContentTransfer->controls.push_back(rawControl);
                _CheckpointContentTransfer(ContentTransferStage::ControlAttached, contentId);
            }

            // We have to pass in our current keybindings, because that's an
            // object that belongs to this TerminalPage, on this thread. If we
            // don't, then when we move the content to another thread, and it
            // tries to handle a key, it'll callback on the original page's
            // stack, inevitably resulting in a wrong_thread.
            const auto control = _SetupControl(rawControl);
            closeOnSetupFailure.release();
            return control;
        }
        return nullptr;
    }

    TermControl TerminalPage::_SetupControl(const TermControl& term)
    {
        // GH#12515: ConPTY assumes it's hidden at the start. If we're not, let it know now.
        if (_visible)
        {
            term.WindowVisibilityChanged(_visible);
        }

        // Even in the case of re-attaching content from another window, this
        // will correctly update the control's owning HWND
        if (_hostingHwnd.has_value())
        {
            term.OwningHwnd(reinterpret_cast<uint64_t>(*_hostingHwnd));
        }

        term.KeyBindings(*_bindings);

        // `_SetupControl` runs exactly once for each freshly created
        // `TermControl`, including the ContentId reattach path that creates a
        // new control around an existing content/core. If an earlier control
        // lifetime on this page already emitted `closed`/`failed` for the same
        // SessionId, drop that stale tombstone now so the new control can emit
        // its own terminal end event exactly once.
        if (const auto paneIdStr = _FindSessionIdForControl(term); !_receivingContentTransfer && !paneIdStr.empty())
        {
            _panesWithEmittedTerminalEndState.erase(paneIdStr);
        }

        _RegisterTerminalEvents(term);
        if (_receivingContentTransfer)
        {
            const auto weakThis = get_weak();
            const winrt::weak_ref<TermControl> weakTerm{ term };
            _receivingContentTransfer->afterCommit.emplace_back([weakThis, weakTerm]() {
                if (const auto page = weakThis.get())
                {
                    if (const auto control = weakTerm.get())
                    {
                        page->_AttachOrUpdateRichTabControl(control);
                    }
                }
            });
        }
        else
        {
            _AttachOrUpdateRichTabControl(term);
        }
        return term;
    }

    // Method Description:
    // - Creates a pane and returns a shared_ptr to it
    // - The caller should handle where the pane goes after creation,
    //   either to split an already existing pane or to create a new tab with it
    // Arguments:
    // - newTerminalArgs: an object that may contain a blob of parameters to
    //   control which profile is created and with possible other
    //   configurations. See CascadiaSettings::BuildSettings for more details.
    // - sourceTab: an optional tab reference that indicates that the created
    //   pane should be a duplicate of the tab's focused pane
    // - existingConnection: optionally receives a connection from the outside
    //   world instead of attempting to create one
    // Return Value:
    // - If the newTerminalArgs required us to open the pane as a new elevated
    //   connection, then we'll return nullptr. Otherwise, we'll return a new
    //   Pane for this connection.
    std::shared_ptr<Pane> TerminalPage::_MakeTerminalPane(const NewTerminalArgs& contentArgs,
                                                          const winrt::TerminalApp::Tab& sourceTab,
                                                          TerminalConnection::ITerminalConnection existingConnection)
    {
        // Elevation and resume enrichment must not mutate reusable action arguments.
        const NewTerminalArgs newTerminalArgs{ contentArgs ? contentArgs.Copy().as<NewTerminalArgs>() : nullptr };

        // First things first - Check for making a pane from content ID.
        if (newTerminalArgs &&
            newTerminalArgs.ContentId() != 0)
        {
            // Don't need to worry about duplicating or anything - we'll
            // serialize the actual profile's GUID along with the content guid.
            const uint64_t contentId = newTerminalArgs.ContentId();
            const auto& profile = _settings.GetProfileForArgs(newTerminalArgs);
            const auto control = _AttachControlToContent(contentId, newTerminalArgs);
            if (!control)
            {
                if (_receivingContentTransfer)
                {
                    throw winrt::hresult_error{ E_INVALIDARG, L"The transferred content is no longer available." };
                }
                newTerminalArgs.ContentId(0);
                return _MakeTerminalPane(newTerminalArgs, sourceTab, existingConnection);
            }
            std::shared_ptr<Pane> createdPane;
            auto closeOnFailure = wil::scope_exit([&]() noexcept {
                try
                {
                    if (createdPane)
                    {
                        createdPane->Shutdown();
                    }
                    else
                    {
                        control.Close();
                    }
                }
                CATCH_LOG()
            });
            auto paneContent{ winrt::make<TerminalPaneContent>(profile, _terminalSettingsCache, control, _manager) };
            auto resultPane = std::make_shared<Pane>(paneContent);
            createdPane = resultPane;

            closeOnFailure.release();
            return resultPane;
        }

        Settings::TerminalSettingsCreateResult controlSettings{ nullptr };
        Profile profile{ nullptr };

        if (const auto& tabImpl{ _GetTabImpl(sourceTab) })
        {
            profile = newTerminalArgs ? _SourceTerminalProfileForTab(tabImpl) : tabImpl->GetFocusedProfile();
            if (profile)
            {
                // TODO GH#5047 If we cache the NewTerminalArgs, we no longer need to do this.
                profile = GetClosestProfileForDuplicationOfProfile(profile);
                controlSettings = Settings::TerminalSettings::CreateWithProfile(_settings, profile);
                if (newTerminalArgs && newTerminalArgs.Elevate())
                {
                    NewTerminalArgs duplicateSettingsArgs;
                    duplicateSettingsArgs.Profile(Utils::GuidToString(profile.Guid()));
                    duplicateSettingsArgs.Elevate(newTerminalArgs.Elevate());
                    controlSettings = Settings::TerminalSettings::CreateWithNewTerminalArgs(_settings, duplicateSettingsArgs);
                }
                const auto workingDirectory = newTerminalArgs ? newTerminalArgs.StartingDirectory() :
                                                                tabImpl->GetActiveTerminalControl().WorkingDirectory();
                if (!workingDirectory.empty() && (newTerminalArgs || Utils::IsValidDirectory(workingDirectory.c_str())))
                {
                    controlSettings.DefaultSettings()->StartingDirectory(workingDirectory);
                }
            }
        }
        if (!profile)
        {
            profile = _settings.GetProfileForArgs(newTerminalArgs);
            controlSettings = Settings::TerminalSettings::CreateWithNewTerminalArgs(_settings, newTerminalArgs);
        }

        // Try to handle auto-elevation
        if (_maybeElevate(newTerminalArgs, controlSettings, profile))
        {
            return nullptr;
        }

        const auto sessionId = controlSettings.DefaultSettings()->SessionId();
        const auto hasSessionId = sessionId != winrt::guid{};

        TerminalConnection::ITerminalConnection connection{ nullptr };
        if (existingConnection)
        {
            connection = existingConnection;
            connection.Resize(controlSettings.DefaultSettings()->InitialRows(), controlSettings.DefaultSettings()->InitialCols());
        }
        else
        {
            connection = _CreateConnectionFromSettings(profile, *controlSettings.DefaultSettings(), hasSessionId);
        }

        TerminalConnection::ITerminalConnection debugConnection{ nullptr };
        if (_settings.GlobalSettings().DebugFeaturesEnabled())
        {
            const auto window = CoreWindow::GetForCurrentThread();
            const auto rAltState = window.GetKeyState(VirtualKey::RightMenu);
            const auto lAltState = window.GetKeyState(VirtualKey::LeftMenu);
            const auto bothAltsPressed = WI_IsFlagSet(lAltState, CoreVirtualKeyStates::Down) &&
                                         WI_IsFlagSet(rAltState, CoreVirtualKeyStates::Down);
            if (bothAltsPressed)
            {
                std::tie(connection, debugConnection) = OpenDebugTapConnection(connection);
            }
        }

        const auto control = _CreateNewControlAndContent(controlSettings, connection);

        if (hasSessionId)
        {
            using namespace std::string_view_literals;

            const auto settingsDir = CascadiaSettings::SettingsDirectory();
            const auto admin = IsRunningElevated();
            const auto filenamePrefix = admin ? L"elevated_"sv : L"buffer_"sv;
            const auto path = fmt::format(FMT_COMPILE(L"{}\\{}{}.txt"), settingsDir, filenamePrefix, sessionId);
            control.RestoreFromPath(path);
        }

        auto paneContent{ winrt::make<TerminalPaneContent>(profile, _terminalSettingsCache, control, _manager) };

        auto resultPane = std::make_shared<Pane>(paneContent);

        if (debugConnection) // this will only be set if global debugging is on and tap is active
        {
            auto newControl = _CreateNewControlAndContent(controlSettings, debugConnection);
            // Split (auto) with the debug tap.
            auto debugContent{ winrt::make<TerminalPaneContent>(profile, _terminalSettingsCache, newControl, _manager) };
            auto debugPane = std::make_shared<Pane>(debugContent);

            // Since we're doing this split directly on the pane (instead of going through Tab,
            // we need to handle the panes 'active' states

            // Set the pane we're splitting to active (otherwise Split will not do anything)
            resultPane->SetActive();
            auto [original, _] = resultPane->Split(SplitDirection::Automatic, 0.5f, debugPane);

            // Set the non-debug pane as active
            resultPane->ClearActive();
            original->SetActive();
        }

        return resultPane;
    }

    // NOTE: callers of _MakePane should be able to accept nullptr as a return
    // value gracefully.
    std::shared_ptr<Pane> TerminalPage::_MakePane(const INewContentArgs& contentArgs,
                                                  const winrt::TerminalApp::Tab& sourceTab,
                                                  TerminalConnection::ITerminalConnection existingConnection)

    {
        const auto& newTerminalArgs{ contentArgs.try_as<NewTerminalArgs>() };
        if (contentArgs == nullptr || newTerminalArgs != nullptr || contentArgs.Type().empty())
        {
            // Terminals are of course special, and have to deal with debug taps, duplicating the tab, etc.
            return _MakeTerminalPane(newTerminalArgs, sourceTab, existingConnection);
        }

        IPaneContent content{ nullptr };

        const auto& paneType{ contentArgs.Type() };
        if (paneType == L"scratchpad")
        {
            const auto& scratchPane{ winrt::make_self<ScratchpadContent>() };

            // This is maybe a little wacky - add our key event handler to the pane
            // we made. So that we can get actions for keys that the content didn't
            // handle.
            scratchPane->GetRoot().KeyDown({ get_weak(), &TerminalPage::_KeyDownHandler });

            content = *scratchPane;
        }
        else if (paneType == L"settings")
        {
            content = _makeSettingsContent();
        }
        else if (paneType == L"snippets")
        {
            // Prevent the user from opening a bunch of snippets panes.
            //
            // Look at the focused tab, and if it already has one, then just focus it.
            if (const auto& focusedTab{ _GetFocusedTabImpl() })
            {
                const auto rootPane{ focusedTab->GetRootPane() };
                const bool found = rootPane == nullptr ? false : rootPane->WalkTree([](const auto& p) -> bool {
                    if (const auto& snippets{ p->GetContent().try_as<SnippetsPaneContent>() })
                    {
                        snippets->Focus(FocusState::Programmatic);
                        return true;
                    }
                    return false;
                });
                // Bail out if we already found one.
                if (found)
                {
                    return nullptr;
                }
            }

            const auto& tasksContent{ winrt::make_self<SnippetsPaneContent>() };
            tasksContent->UpdateSettings(_settings);
            tasksContent->GetRoot().KeyDown({ this, &TerminalPage::_KeyDownHandler });
            tasksContent->DispatchCommandRequested({ this, &TerminalPage::_OnDispatchCommandRequested });
            if (const auto& termControl{ _GetActiveControl() })
            {
                tasksContent->SetLastActiveControl(termControl);
            }

            content = *tasksContent;
        }
        else if (paneType == L"x-markdown")
        {
            if (Feature_MarkdownPane::IsEnabled())
            {
                const auto& markdownContent{ winrt::make_self<MarkdownPaneContent>(L"") };
                markdownContent->UpdateSettings(_settings);
                markdownContent->GetRoot().KeyDown({ this, &TerminalPage::_KeyDownHandler });

                // This one doesn't use DispatchCommand, because we don't create
                // Command's freely at runtime like we do with just plain old actions.
                markdownContent->DispatchActionRequested([weak = get_weak()](const auto& sender, const auto& actionAndArgs) {
                    if (const auto& page{ weak.get() })
                    {
                        page->_actionDispatch->DoAction(sender, actionAndArgs);
                    }
                });
                if (const auto& termControl{ _GetActiveControl() })
                {
                    markdownContent->SetLastActiveControl(termControl);
                }

                content = *markdownContent;
            }
        }

        assert(content);

        return std::make_shared<Pane>(content);
    }

    void TerminalPage::_restartPaneConnection(
        const TerminalApp::TerminalPaneContent& paneContent,
        const winrt::Windows::Foundation::IInspectable&)
    {
        // Note: callers are likely passing in `nullptr` as the args here, as
        // the TermControl.RestartTerminalRequested event doesn't actually pass
        // any args upwards itself. If we ever change this, make sure you check
        // for nulls
        if (const auto& connection{ _duplicateConnectionForRestart(paneContent) })
        {
            _RestartPaneWithConnection(paneContent, connection);
        }
    }

    void TerminalPage::_RestartPaneWithConnection(
        const TerminalApp::TerminalPaneContent& paneContent,
        const TerminalConnection::ITerminalConnection& connection)
    {
        const auto& termControl = paneContent.GetTermControl();
        // Reset the terminal's VT state before attaching the new connection.
        // The previous client may have left dirty modes (e.g., bracketed
        // paste, mouse tracking, alternate buffer, kitty keyboard) that
        // would corrupt input/output for the new shell process.
        termControl.HardResetWithoutErase();
        termControl.Connection(connection);
        if (_pendingRestoredSessionBindings.contains(connection.SessionId()))
        {
            if (const auto tab = _FindTabByStableId(winrt::to_hstring(_FindTabIdForControl(termControl))))
            {
                _NotifyRestoredSessionBindings(tab);
            }
        }
        connection.Start();
    }

    // Method Description:
    // - Sets background image and applies its settings (stretch, opacity and alignment)
    // - Checks path validity
    // Arguments:
    // - newAppearance
    // Return Value:
    // - <none>
    void TerminalPage::_SetBackgroundImage(const winrt::Microsoft::Terminal::Settings::Model::IAppearanceConfig& newAppearance)
    {
        if (!_settings.GlobalSettings().UseBackgroundImageForWindow())
        {
            _tabContent.Background(nullptr);
            return;
        }

        const auto path = newAppearance.BackgroundImagePath().Resolved();
        if (path.empty())
        {
            _tabContent.Background(nullptr);
            return;
        }

        Windows::Foundation::Uri imageUri{ nullptr };
        try
        {
            imageUri = Windows::Foundation::Uri{ path };
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION();
            _tabContent.Background(nullptr);
            return;
        }
        // Check if the image brush is already pointing to the image
        // in the modified settings; if it isn't (or isn't there),
        // set a new image source for the brush

        auto brush = _tabContent.Background().try_as<Media::ImageBrush>();
        Media::Imaging::BitmapImage imageSource = brush == nullptr ? nullptr : brush.ImageSource().try_as<Media::Imaging::BitmapImage>();

        if (imageSource == nullptr ||
            imageSource.UriSource() == nullptr ||
            !imageSource.UriSource().Equals(imageUri))
        {
            Media::ImageBrush b{};
            // Note that BitmapImage handles the image load asynchronously,
            // which is especially important since the image
            // may well be both large and somewhere out on the
            // internet.
            Media::Imaging::BitmapImage image(imageUri);
            b.ImageSource(image);
            _tabContent.Background(b);
        }

        // Pull this into a separate block. If the image didn't change, but the
        // properties of the image did, we should still update them.
        if (const auto newBrush{ _tabContent.Background().try_as<Media::ImageBrush>() })
        {
            newBrush.Stretch(newAppearance.BackgroundImageStretchMode());
            newBrush.Opacity(newAppearance.BackgroundImageOpacity());
        }
    }

    // Method Description:
    // - Hook up keybindings, and refresh the UI of the terminal.
    //   This includes update the settings of all the tabs according
    //   to their profiles, update the title and icon of each tab, and
    //   finally create the tab flyout
    void TerminalPage::_RefreshUIForSettingsReload()
    {
        // Re-wire the keybindings to their handlers, as we'll have created a
        // new AppKeyBindings object.
        _HookupKeyBindings(_settings.ActionMap());

        // Refresh UI elements

        // Recreate the TerminalSettings cache here. We'll use that as we're
        // updating terminal panes, so that we don't have to build a _new_
        // TerminalSettings for every profile we update - we can just look them
        // up the previous ones we built.
        _terminalSettingsCache->Reset(_settings);

        for (const auto& tab : _tabs)
        {
            if (auto tabImpl{ _GetTabImpl(tab) })
            {
                // Let the tab know that there are new settings. It's up to each content to decide what to do with them.
                tabImpl->UpdateSettings(_settings);
                {
                }

                // Update the icon of the tab for the currently focused profile in that tab.
                // Only do this for TerminalTabs. Other types of tabs won't have multiple panes
                // and profiles so the Title and Icon will be set once and only once on init.
                _UpdateTabIcon(*tabImpl);

                // Force the TerminalTab to re-grab its currently active control's title.
                tabImpl->UpdateTitle();
            }

            auto tabImpl{ winrt::get_self<Tab>(tab) };
            tabImpl->SetActionMap(_settings.ActionMap());
        }

        _ApplyTabListProjection(nullptr, false);

        winrt::get_self<TabStrip>(_tabStrip)->RefreshHistoryIcons([this](const auto& item) {
            return _ResolveSidebarHistoryIconPath(item);
        });

        if (const auto focusedTab{ _GetFocusedTabImpl() })
        {
            if (const auto profile{ focusedTab->GetFocusedProfile() })
            {
                _SetBackgroundImage(profile.DefaultAppearance());
            }
        }

        // repopulate the new tab button's flyout with entries for each
        // profile, which might have changed
        _UpdateTabWidthMode();
        _CreateNewTabFlyout();

        // Reload the current value of alwaysOnTop from the settings file. This
        // will let the user hot-reload this setting, but any runtime changes to
        // the alwaysOnTop setting will be lost.
        _isAlwaysOnTop = _settings.GlobalSettings().AlwaysOnTop();
        AlwaysOnTopChanged.raise(*this, nullptr);

        _showTabsFullscreen = _settings.GlobalSettings().ShowTabsFullscreen();
        if (_isVerticalLayout)
        {
            _UpdateTabView();
        }

        // Settings AllowDependentAnimations will affect whether animations are
        // enabled application-wide, so we don't need to check it each time we
        // want to create an animation.
        WUX::Media::Animation::Timeline::AllowDependentAnimations(!_settings.GlobalSettings().DisableAnimations());

        _tabRow.ShowElevationShield(IsRunningElevated() && _settings.GlobalSettings().ShowAdminShield());

        // Apply the ShowWorkspacesButton theme setting.
        if (const auto theme = _settings.GlobalSettings().CurrentTheme())
        {
            _tabRow.ShowWorkspacesButton(theme.Window() ? theme.Window().ShowWorkspacesButton() : true);
        }

        Media::SolidColorBrush transparent{ Windows::UI::Colors::Transparent() };
        _tabView.Background(transparent);

        ////////////////////////////////////////////////////////////////////////
        // Begin Theme handling
        _updateThemeColors();
        _updateAllTabCloseButtons();

        // The user may have changed the "show title in titlebar" setting.
        TitleChanged.raise(*this, nullptr);
        if (const auto reloadTheme = _settings.GlobalSettings().CurrentTheme())
        {
        const auto visibility = (reloadTheme && reloadTheme.Tab()) ?
                                    reloadTheme.Tab().ShowCloseButton() :
                                    Settings::Model::TabCloseButtonVisibility::Always;

        _tabItemMiddleClickHookEnabled = visibility == Settings::Model::TabCloseButtonVisibility::Never;

        for (const auto& tab : _tabs)
        {
            tab.CloseButtonVisibility(visibility);
            if (_isVerticalLayout)
            {
                winrt::get_self<implementation::TabStrip>(_tabStrip)->PrepareTabItem(tab.TabViewItem());
            }
        }

        switch (visibility)
        {
        case Settings::Model::TabCloseButtonVisibility::Never:
            _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::Auto);
            break;
        case Settings::Model::TabCloseButtonVisibility::Hover:
            _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::OnPointerOver);
            break;
        case Settings::Model::TabCloseButtonVisibility::ActiveOnly:
        default:
            _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::Always);
            break;
        }
        }
    }

    // Method Description:
    // - Sets the initial actions to process on startup. We'll make a copy of
    //   this list, and process these actions when we're loaded.
    // - This function will have no effective result after Create() is called.
    // Arguments:
    // - actions: a list of Actions to process on startup.
    // Return Value:
    // - <none>
    void TerminalPage::SetStartupActions(std::vector<ActionAndArgs> actions)
    {
        _startupActions = std::move(actions);
        _startupSidebarCollapsed.reset();
    }

    void TerminalPage::SetStartupConnection(ITerminalConnection connection)
    {
        _startupConnection = std::move(connection);
    }

    winrt::TerminalApp::IDialogPresenter TerminalPage::DialogPresenter() const
    {
        return _dialogPresenter.get();
    }

    void TerminalPage::DialogPresenter(winrt::TerminalApp::IDialogPresenter dialogPresenter)
    {
        _dialogPresenter = dialogPresenter;
    }

    // Method Description:
    // - Get the combined taskbar state for the page. This is the combination of
    //   all the states of all the tabs, which are themselves a combination of
    //   all their panes. Taskbar states are given a priority based on the rules
    //   in:
    //   https://docs.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-itaskbarlist3-setprogressstate
    //   under "How the Taskbar Button Chooses the Progress Indicator for a Group"
    // Arguments:
    // - <none>
    // Return Value:
    // - A TaskbarState object representing the combined taskbar state and
    //   progress percentage of all our tabs.
    winrt::TerminalApp::TaskbarState TerminalPage::TaskbarState() const
    {
        auto state{ winrt::make<winrt::TerminalApp::implementation::TaskbarState>() };

        for (const auto& tab : _tabs)
        {
            if (auto tabImpl{ _GetTabImpl(tab) })
            {
                auto tabState{ tabImpl->GetCombinedTaskbarState() };
                // lowest priority wins
                if (tabState.Priority() < state.Priority())
                {
                    state = tabState;
                }
            }
        }

        return state;
    }

    // Method Description:
    // - This is the method that App will call when the titlebar
    //   has been clicked. It dismisses any open flyouts.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::TitlebarClicked()
    {
        if (_newTabButton && _newTabButton.Flyout())
        {
            _newTabButton.Flyout().Hide();
        }
        if (_tabStrip)
        {
            winrt::get_self<implementation::TabStrip>(_tabStrip)->DismissDisplayOptions();
        }
        _DismissTabContextMenus();
    }

    // Method Description:
    // - Notifies all attached console controls that the visibility of the
    //   hosting window has changed. The underlying PTYs may need to know this
    //   for the proper response to `::GetConsoleWindow()` from a Win32 console app.
    // Arguments:
    // - showOrHide: Show is true; hide is false.
    // Return Value:
    // - <none>
    void TerminalPage::WindowVisibilityChanged(const bool showOrHide)
    {
        _visible = showOrHide;
        for (const auto& tab : _tabs)
        {
            if (auto tabImpl{ _GetTabImpl(tab) })
            {
                // Manually enumerate the panes in each tab; this will let us recycle TerminalSettings
                // objects but only have to iterate one time.
                tabImpl->GetRootPane()->WalkTree([&](auto&& pane) {
                    if (auto control = pane->GetTerminalControl())
                    {
                        control.WindowVisibilityChanged(showOrHide);
                    }
                });
            }
        }
    }

    // Method Description:
    // - Called when the user tries to do a search using keybindings.
    //   This will tell the active terminal control of the passed tab
    //   to create a search box and enable find process.
    // Arguments:
    // - tab: the tab where the search box should be created
    // Return Value:
    // - <none>
    void TerminalPage::_Find(const Tab& tab)
    {
        if (const auto& control{ tab.GetActiveTerminalControl() })
        {
            control.CreateSearchBoxControl();
        }
    }

    // Method Description:
    // - Toggles borderless mode. Hides the tab row, and raises our
    //   FocusModeChanged event.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::ToggleFocusMode()
    {
        SetFocusMode(!_isInFocusMode);
    }

    void TerminalPage::SetFocusMode(const bool inFocusMode)
    {
        const auto newInFocusMode = inFocusMode;
        if (newInFocusMode != FocusMode())
        {
            _isInFocusMode = newInFocusMode;
            _UpdateTabView();
            FocusModeChanged.raise(*this, nullptr);
        }
    }

    // Method Description:
    // - Toggles fullscreen mode. Hides the tab row, and raises our
    //   FullscreenChanged event.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::ToggleFullscreen()
    {
        SetFullscreen(!_isFullscreen);
    }

    // Method Description:
    // - Toggles always on top mode. Raises our AlwaysOnTopChanged event.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::ToggleAlwaysOnTop()
    {
        _isAlwaysOnTop = !_isAlwaysOnTop;
        AlwaysOnTopChanged.raise(*this, nullptr);
    }

    // Method Description:
    // - Sets the tab split button color when a new tab color is selected
    // Arguments:
    // - color: The color of the newly selected tab, used to properly calculate
    //          the foreground color of the split button (to match the font
    //          color of the tab)
    // - accentColor: the actual color we are going to use to paint the tab row and
    //                split button, so that there is some contrast between the tab
    //                and the non-client are behind it
    // Return Value:
    // - <none>
    void TerminalPage::_SetNewTabButtonColor(const til::color color, const til::color accentColor)
    {
        constexpr auto lightnessThreshold = 0.6f;
        // TODO GH#3327: Look at what to do with the tab button when we have XAML theming
        const auto isBrightColor = ColorFix::GetLightness(color) >= lightnessThreshold;
        const auto isLightAccentColor = ColorFix::GetLightness(accentColor) >= lightnessThreshold;
        const auto hoverColorAdjustment = isLightAccentColor ? -0.05f : 0.05f;
        const auto pressedColorAdjustment = isLightAccentColor ? -0.1f : 0.1f;

        const auto foregroundColor = isBrightColor ? Colors::Black() : Colors::White();
        auto backgroundColor = accentColor;
        auto hoverColor = til::color{ ColorFix::AdjustLightness(accentColor, hoverColorAdjustment) };
        auto pressedColor = til::color{ ColorFix::AdjustLightness(accentColor, pressedColorAdjustment) };
        if (!winrt::Windows::UI::ViewManagement::AccessibilitySettings{}.HighContrast())
        {
            // Share the chrome background even when Acrylic is disabled or unfocused.
            backgroundColor = Colors::Transparent();
            hoverColor = isLightAccentColor ? Colors::Black() : Colors::White();
            pressedColor = hoverColor;
            hoverColor.a = 13;
            pressedColor.a = 26;
        }

        Media::SolidColorBrush backgroundBrush{ backgroundColor };
        Media::SolidColorBrush backgroundHoverBrush{ hoverColor };
        Media::SolidColorBrush backgroundPressedBrush{ pressedColor };
        Media::SolidColorBrush foregroundBrush{ foregroundColor };

        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonBackground"), backgroundBrush);
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonBackgroundPointerOver"), backgroundHoverBrush);
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonBackgroundPressed"), backgroundPressedBrush);

        // Load bearing: The SplitButton uses SplitButtonForegroundSecondary for
        // the secondary button, but {TemplateBinding Foreground} for the
        // primary button.
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonForeground"), foregroundBrush);
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonForegroundPointerOver"), foregroundBrush);
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonForegroundPressed"), foregroundBrush);
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonForegroundSecondary"), foregroundBrush);
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonForegroundSecondaryPressed"), foregroundBrush);

        _newTabButton.Background(backgroundBrush);
        _newTabButton.Foreground(foregroundBrush);

        // WinUI 2 has no lightweight resource for the divider's height.
        _newTabButton.ApplyTemplate();
        const auto divider = _newTabButton.as<WUX::Controls::IControlProtected>().GetTemplateChild(L"DividerBackgroundGrid").try_as<FrameworkElement>();
        LOG_HR_IF_MSG(E_UNEXPECTED, !divider, "The new-tab SplitButton template is missing its divider.");
        if (divider)
        {
            divider.Height(16);
            divider.VerticalAlignment(VerticalAlignment::Center);
        }

        // This is just like what we do in Tab::_RefreshVisualState. We need
        // to manually toggle the visual state, so the setters in the visual
        // state group will re-apply, and set our currently selected colors in
        // the resources.
        VisualStateManager::GoToState(_newTabButton, L"FlyoutOpen", true);
        VisualStateManager::GoToState(_newTabButton, L"Normal", true);

        // A custom chrome background can differ from the inherited application theme.
        // High contrast ignores RequestedTheme, retaining system resources without clearing this override.
        const auto railToggle = winrt::get_self<TabRowControl>(_tabRow)->VerticalRailToggleButton();
        const til::color chromeColor{ ThemeColor::ColorFromBrush(TitlebarBrush()) };
        railToggle.RequestedTheme(ColorFix::GetLightness(chromeColor) >= lightnessThreshold ? ElementTheme::Light : ElementTheme::Dark);
    }

    // Method Description:
    // - Clears the tab split button color to a system color
    //   (or white if none is found) when the tab's color is cleared
    // - Clears the tab row color to a system color
    //   (or white if none is found) when the tab's color is cleared
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::_ClearNewTabButtonColor()
    {
        // TODO GH#3327: Look at what to do with the tab button when we have XAML theming
        winrt::hstring keys[] = {
            L"SplitButtonBackground",
            L"SplitButtonBackgroundPointerOver",
            L"SplitButtonBackgroundPressed",
            L"SplitButtonForeground",
            L"SplitButtonForegroundSecondary",
            L"SplitButtonForegroundPointerOver",
            L"SplitButtonForegroundPressed",
            L"SplitButtonForegroundSecondaryPressed"
        };

        // simply clear any of the colors in the split button's dict
        for (auto keyString : keys)
        {
            auto key = winrt::box_value(keyString);
            if (_newTabButton.Resources().HasKey(key))
            {
                _newTabButton.Resources().Remove(key);
            }
        }

        const auto res = Application::Current().Resources();

        const auto defaultBackgroundKey = winrt::box_value(L"TabViewItemHeaderBackground");
        const auto defaultForegroundKey = winrt::box_value(L"SystemControlForegroundBaseHighBrush");
        winrt::Windows::UI::Xaml::Media::SolidColorBrush backgroundBrush;
        winrt::Windows::UI::Xaml::Media::SolidColorBrush foregroundBrush;

        // TODO: Related to GH#3917 - I think if the system is set to "Dark"
        // theme, but the app is set to light theme, then this lookup still
        // returns to us the dark theme brushes. There's gotta be a way to get
        // the right brushes...
        // See also GH#5741
        if (res.HasKey(defaultBackgroundKey))
        {
            auto obj = res.Lookup(defaultBackgroundKey);
            backgroundBrush = obj.try_as<winrt::Windows::UI::Xaml::Media::SolidColorBrush>();
        }
        else
        {
            backgroundBrush = winrt::Windows::UI::Xaml::Media::SolidColorBrush{ winrt::Windows::UI::Colors::Black() };
        }

        if (res.HasKey(defaultForegroundKey))
        {
            auto obj = res.Lookup(defaultForegroundKey);
            foregroundBrush = obj.try_as<winrt::Windows::UI::Xaml::Media::SolidColorBrush>();
        }
        else
        {
            foregroundBrush = winrt::Windows::UI::Xaml::Media::SolidColorBrush{ winrt::Windows::UI::Colors::White() };
        }

        _newTabButton.Background(backgroundBrush);
        _newTabButton.Foreground(foregroundBrush);
    }

    // Function Description:
    // - This is a helper method to get the commandline out of a
    //   ExecuteCommandline action, break it into subcommands, and attempt to
    //   parse it into actions. This is used by _HandleExecuteCommandline for
    //   processing commandlines in the current WT window.
    // Arguments:
    // - args: the ExecuteCommandlineArgs to synthesize a list of startup actions for.
    // Return Value:
    // - an empty list if we failed to parse; otherwise, a list of actions to execute.
    std::vector<ActionAndArgs> TerminalPage::ConvertExecuteCommandlineToActions(const ExecuteCommandlineArgs& args)
    {
        ::TerminalApp::AppCommandlineArgs appArgs;
        if (appArgs.ParseArgs(args) == 0)
        {
            return appArgs.GetStartupActions();
        }

        return {};
    }

    void TerminalPage::_FocusActiveControl(IInspectable /*sender*/,
                                           IInspectable /*eventArgs*/)
    {
        _FocusCurrentTab(false);
    }

    bool TerminalPage::FocusMode() const
    {
        return _isInFocusMode;
    }

    bool TerminalPage::Fullscreen() const
    {
        return _isFullscreen;
    }

    // Method Description:
    // - Returns true if we're currently in "Always on top" mode. When we're in
    //   always on top mode, the window should be on top of all other windows.
    //   If multiple windows are all "always on top", they'll maintain their own
    //   z-order, with all the windows on top of all other non-topmost windows.
    // Arguments:
    // - <none>
    // Return Value:
    // - true if we should be in "always on top" mode
    bool TerminalPage::AlwaysOnTop() const
    {
        return _isAlwaysOnTop;
    }

    // Method Description:
    // - Returns true if the tab row should be visible when we're in full screen
    //   state.
    // Arguments:
    // - <none>
    // Return Value:
    // - true if the tab row should be visible in full screen state
    bool TerminalPage::ShowTabsFullscreen() const
    {
        return _showTabsFullscreen;
    }

    // Method Description:
    // - Updates the visibility of the tab row when in fullscreen state.
    void TerminalPage::SetShowTabsFullscreen(bool newShowTabsFullscreen)
    {
        if (_showTabsFullscreen == newShowTabsFullscreen)
        {
            return;
        }

        _showTabsFullscreen = newShowTabsFullscreen;

        // if we're currently in fullscreen, update tab view to make
        // sure tabs are given the correct visibility
        if (_isFullscreen)
        {
            _UpdateTabView();
        }
    }

    void TerminalPage::SetFullscreen(bool newFullscreen)
    {
        if (_isFullscreen == newFullscreen)
        {
            return;
        }
        _isFullscreen = newFullscreen;
        _UpdateTabView();
        FullscreenChanged.raise(*this, nullptr);
    }

    // Method Description:
    // - Updates the page's state for isMaximized when the window changes externally.
    void TerminalPage::Maximized(bool newMaximized)
    {
        _isMaximized = newMaximized;
    }

    // Method Description:
    // - Asks the window to change its maximized state.
    void TerminalPage::RequestSetMaximized(bool newMaximized)
    {
        if (_isMaximized == newMaximized)
        {
            return;
        }
        _isMaximized = newMaximized;
        ChangeMaximizeRequested.raise(*this, nullptr);
    }

    TerminalApp::IPaneContent TerminalPage::_makeSettingsContent()
    {
        if (auto app{ winrt::Windows::UI::Xaml::Application::Current().try_as<winrt::TerminalApp::App>() })
        {
            if (auto appPrivate{ winrt::get_self<implementation::App>(app) })
            {
                // Lazily load the Settings UI components so that we don't do it on startup.
                appPrivate->PrepareForSettingsUI();
            }
        }

        // Create the SUI pane content
        auto settingsContent{ winrt::make_self<SettingsPaneContent>(_settings) };
        auto sui = settingsContent->SettingsUI();
        sui.FlowDirection(_isRightToLeft ? FlowDirection::RightToLeft : FlowDirection::LeftToRight);
        _settingsMainPage = sui;

        if (_hostingHwnd)
        {
            sui.SetHostingWindow(reinterpret_cast<uint64_t>(*_hostingHwnd));
        }

        // GH#8767 - let unhandled keys in the SUI try to run commands too.
        sui.KeyDown({ get_weak(), &TerminalPage::_KeyDownHandler });

        sui.OpenJson([weakThis{ get_weak() }](auto&& /*s*/, winrt::Microsoft::Terminal::Settings::Model::SettingsTarget e) {
            if (auto page{ weakThis.get() })
            {
                page->_LaunchSettings(e);
            }
        });

        sui.ShowDialogRequested([weakThis{ get_weak() }](auto&&, const ContentDialog& dialog) -> safe_void_coroutine {
            if (const auto page = weakThis.get())
            {
                if (const auto presenter = page->DialogPresenter())
                {
                    co_await presenter.ShowDialog(dialog);
                }
            }
        });

        sui.ShowLoadWarningsDialog([weakThis{ get_weak() }](auto&& /*s*/, const Windows::Foundation::Collections::IVectorView<winrt::Microsoft::Terminal::Settings::Model::SettingsLoadWarnings>& warnings) {
            if (auto page{ weakThis.get() })
            {
                page->ShowLoadWarningsDialog.raise(*page, warnings);
            }
        });

        return *settingsContent;
    }

    // Method Description:
    // - Creates a settings UI tab and focuses it. If there's already a settings UI tab open,
    //   just focus the existing one.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::OpenSettingsUI()
    {
        // If we're holding the settings tab's switch command, don't create a new one, switch to the existing one.
        if (!_settingsTab)
        {
            // Create the tab
            auto resultPane = std::make_shared<Pane>(_makeSettingsContent());
            _settingsTab = _CreateNewTabFromPane(resultPane);
        }
        else
        {
            if (_GetFocusedTab() == _settingsTab)
            {
                if (!_commandPaletteIs(Visibility::Visible))
                {
                    _FocusCurrentTab(false);
                }
            }
            else
            {
                FocusTab(_settingsTab);
            }
        }
    }

    // Method Description:
    // - Returns a com_ptr to the implementation type of the given tab if it's a Tab.
    //   If the tab is not a TerminalTab, returns nullptr.
    // Arguments:
    // - tab: the projected type of a Tab
    // Return Value:
    // - If the tab is a TerminalTab, a com_ptr to the implementation type.
    //   If the tab is not a TerminalTab, nullptr
    winrt::com_ptr<Tab> TerminalPage::_GetTabImpl(const TerminalApp::Tab& tab)
    {
        winrt::com_ptr<Tab> tabImpl;
        tabImpl.copy_from(winrt::get_self<Tab>(tab));
        return tabImpl;
    }

    // Method Description:
    // - Computes the delta for scrolling the tab's viewport.
    // Arguments:
    // - scrollDirection - direction (up / down) to scroll
    // - rowsToScroll - the number of rows to scroll
    // Return Value:
    // - delta - Signed delta, where a negative value means scrolling up.
    int TerminalPage::_ComputeScrollDelta(ScrollDirection scrollDirection, const uint32_t rowsToScroll)
    {
        return scrollDirection == ScrollUp ? -1 * rowsToScroll : rowsToScroll;
    }

    // Method Description:
    // - Reads system settings for scrolling (based on the step of the mouse scroll).
    // Upon failure fallbacks to default.
    // Return Value:
    // - The number of rows to scroll or a magic value of WHEEL_PAGESCROLL
    // indicating that we need to scroll an entire view height
    uint32_t TerminalPage::_ReadSystemRowsToScroll()
    {
        uint32_t systemRowsToScroll;
        if (!SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &systemRowsToScroll, 0))
        {
            LOG_LAST_ERROR();

            // If SystemParametersInfoW fails, which it shouldn't, fall back to
            // Windows' default value.
            return DefaultRowsToScroll;
        }

        return systemRowsToScroll;
    }

    // Method Description:
    // - Displays a dialog stating the "Touch Keyboard and Handwriting Panel
    //   Service" is disabled.
    void TerminalPage::ShowKeyboardServiceWarning() const
    {
        if (!_IsMessageDismissed(InfoBarMessage::KeyboardServiceWarning))
        {
            if (const auto keyboardServiceWarningInfoBar = FindName(L"KeyboardServiceWarningInfoBar").try_as<MUX::Controls::InfoBar>())
            {
                keyboardServiceWarningInfoBar.IsOpen(true);
            }
        }
    }

    // Function Description:
    // - Helper function to get the OS-localized name for the "Touch Keyboard
    //   and Handwriting Panel Service". If we can't open up the service for any
    //   reason, then we'll just return the service's key, "TabletInputService".
    // Return Value:
    // - The OS-localized name for the TabletInputService
    winrt::hstring _getTabletServiceName()
    {
        wil::unique_schandle hManager{ OpenSCManagerW(nullptr, nullptr, 0) };

        if (LOG_LAST_ERROR_IF(!hManager.is_valid()))
        {
            return winrt::hstring{ TabletInputServiceKey };
        }

        DWORD cchBuffer = 0;
        const auto ok = GetServiceDisplayNameW(hManager.get(), TabletInputServiceKey.data(), nullptr, &cchBuffer);

        // Windows 11 doesn't have a TabletInputService.
        // (It was renamed to TextInputManagementService, because people kept thinking that a
        // service called "tablet-something" is system-irrelevant on PCs and can be disabled.)
        if (ok || GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        {
            return winrt::hstring{ TabletInputServiceKey };
        }

        std::wstring buffer;
        cchBuffer += 1; // Add space for a null
        buffer.resize(cchBuffer);

        if (LOG_LAST_ERROR_IF(!GetServiceDisplayNameW(hManager.get(),
                                                      TabletInputServiceKey.data(),
                                                      buffer.data(),
                                                      &cchBuffer)))
        {
            return winrt::hstring{ TabletInputServiceKey };
        }
        return winrt::hstring{ buffer };
    }

    // Method Description:
    // - Return the fully-formed warning message for the
    //   "KeyboardServiceDisabled" InfoBar. This InfoBar is used to warn the user
    //   if the keyboard service is disabled, and uses the OS localization for
    //   the service's actual name. It's bound to the bar in XAML.
    // Return Value:
    // - The warning message, including the OS-localized service name.
    winrt::hstring TerminalPage::KeyboardServiceDisabledText()
    {
        const auto serviceName{ _getTabletServiceName() };
        const auto text{ RS_fmt(L"KeyboardServiceWarningText", serviceName) };
        return winrt::hstring{ text };
    }

    // Method Description:
    // - Update the RequestedTheme of the specified FrameworkElement and all its
    //   Parent elements. We need to do this so that we can actually theme all
    //   of the elements of the TeachingTip. See GH#9717
    // Arguments:
    // - element: The TeachingTip to set the theme on.
    // Return Value:
    // - <none>
    void TerminalPage::_UpdateTeachingTipTheme(winrt::Windows::UI::Xaml::FrameworkElement element)
    {
        auto theme{ _settings.GlobalSettings().CurrentTheme() };
        auto requestedTheme{ theme.RequestedTheme() };
        while (element)
        {
            element.RequestedTheme(requestedTheme);
            element = element.Parent().try_as<winrt::Windows::UI::Xaml::FrameworkElement>();
        }
    }

    // Method Description:
    // - Display the name and ID of this window in a TeachingTip. If the window
    //   has no name, the name will be presented as "<unnamed-window>".
    // - This can be invoked by either:
    //   * An identifyWindow action, that displays the info only for the current
    //     window
    //   * An identifyWindows action, that displays the info for all windows.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::IdentifyWindow()
    {
        // If we haven't ever loaded the TeachingTip, then do so now and
        // create the toast for it.
        if (_windowIdToast == nullptr)
        {
            if (auto tip{ FindName(L"WindowIdToast").try_as<MUX::Controls::TeachingTip>() })
            {
                _windowIdToast = std::make_shared<Toast>(tip);
                // IsLightDismissEnabled == true is bugged and poorly interacts with multi-windowing.
                // It causes the tip to be immediately dismissed when another tip is opened in another window.
                tip.IsLightDismissEnabled(false);
                // Make sure to use the weak ref when setting up this callback.
                tip.Closed({ get_weak(), &TerminalPage::_FocusActiveControl });
            }
        }
        _UpdateTeachingTipTheme(WindowIdToast().try_as<winrt::Windows::UI::Xaml::FrameworkElement>());

        if (_windowIdToast != nullptr)
        {
            _windowIdToast->Open();
        }
    }

    void TerminalPage::ShowTerminalWorkingDirectory()
    {
        // If we haven't ever loaded the TeachingTip, then do so now and
        // create the toast for it.
        if (_windowCwdToast == nullptr)
        {
            if (auto tip{ FindName(L"WindowCwdToast").try_as<MUX::Controls::TeachingTip>() })
            {
                _windowCwdToast = std::make_shared<Toast>(tip);
                // Make sure to use the weak ref when setting up this
                // callback.
                tip.Closed({ get_weak(), &TerminalPage::_FocusActiveControl });
            }
        }
        _UpdateTeachingTipTheme(WindowCwdToast().try_as<winrt::Windows::UI::Xaml::FrameworkElement>());

        if (_windowCwdToast != nullptr)
        {
            _windowCwdToast->Open();
        }
    }

    // Method Description:
    // - Called when the user hits the "Ok" button on the WindowRenamer TeachingTip.
    // - Will raise an event that will bubble up to the monarch, asking if this
    //   name is acceptable.
    //   - we'll eventually get called back in TerminalPage::WindowName(hstring).
    // Arguments:
    // - <unused>
    // Return Value:
    // - <none>
    void TerminalPage::_WindowRenamerActionClick(const IInspectable& /*sender*/,
                                                 const IInspectable& /*eventArgs*/)
    {
        auto newName = WindowRenamerTextBox().Text();
        _RequestWindowRename(newName);
    }

    void TerminalPage::_RequestWindowRename(const winrt::hstring& newName)
    {
        auto request = winrt::make<implementation::RenameWindowRequestedArgs>(newName);
        // The WindowRenamer is _not_ a Toast - we want it to stay open until
        // the user dismisses it.
        if (WindowRenamer())
        {
            WindowRenamer().IsOpen(false);
        }
        RenameWindowRequested.raise(*this, request);
        // We can't just use request.Successful here, because the handler might
        // (will) be handling this asynchronously, so when control returns to
        // us, this hasn't actually been handled yet. We'll get called back in
        // RenameFailed if this fails.
        //
        // Theoretically we could do a IAsyncOperation<RenameWindowResult> kind
        // of thing with co_return winrt::make<RenameWindowResult>(false).
    }

    // Method Description:
    // - Used to track if the user pressed enter with the renamer open. If we
    //   immediately focus it after hitting Enter on the command palette, then
    //   the Enter keydown will dismiss the command palette and open the
    //   renamer, and then the enter keyup will go to the renamer. So we need to
    //   make sure both a down and up go to the renamer.
    // Arguments:
    // - e: the KeyRoutedEventArgs describing the key that was released
    // Return Value:
    // - <none>
    void TerminalPage::_WindowRenamerKeyDown(const IInspectable& /*sender*/,
                                             const winrt::Windows::UI::Xaml::Input::KeyRoutedEventArgs& e)
    {
        const auto key = e.OriginalKey();
        if (key == Windows::System::VirtualKey::Enter)
        {
            _renamerPressedEnter = true;
        }
    }

    // Method Description:
    // - Manually handle Enter and Escape for committing and dismissing a window
    //   rename. This is highly similar to the TabHeaderControl's KeyUp handler.
    // Arguments:
    // - e: the KeyRoutedEventArgs describing the key that was released
    // Return Value:
    // - <none>
    void TerminalPage::_WindowRenamerKeyUp(const IInspectable& sender,
                                           const winrt::Windows::UI::Xaml::Input::KeyRoutedEventArgs& e)
    {
        const auto key = e.OriginalKey();
        if (key == Windows::System::VirtualKey::Enter && _renamerPressedEnter)
        {
            // User is done making changes, close the rename box
            _WindowRenamerActionClick(sender, nullptr);
        }
        else if (key == Windows::System::VirtualKey::Escape)
        {
            // User wants to discard the changes they made
            WindowRenamerTextBox().Text(_WindowProperties.WindowName());
            WindowRenamer().IsOpen(false);
            _renamerPressedEnter = false;
        }
    }

    // Method Description:
    // - This function stops people from duplicating the base profile, because
    //   it gets ~ ~ weird ~ ~ when they do. Remove when TODO GH#5047 is done.
    Profile TerminalPage::GetClosestProfileForDuplicationOfProfile(const Profile& profile) const noexcept
    {
        if (profile == _settings.ProfileDefaults())
        {
            return _settings.FindProfile(_settings.GlobalSettings().DefaultProfile());
        }
        return profile;
    }

    // Function Description:
    // - Helper to launch a new WT instance elevated. It'll do this by spawning
    //   a helper process, that will ask the shell to elevate the process for
    //   us. This might cause a UAC prompt. The elevation is performed on a
    //   background thread, as to not block the UI thread.
    // Arguments:
    // - newTerminalArgs: A NewTerminalArgs describing the terminal instance
    //   that should be spawned. The Profile should be filled in with the GUID
    //   of the profile we want to launch.
    // Return Value:
    // - <none>
    // Important: Don't take the param by reference, since we'll be doing work
    // on another thread.
    void TerminalPage::_OpenElevatedWT(NewTerminalArgs newTerminalArgs)
    {
        // BODGY
        //
        // We're going to construct the commandline we want, then toss it to a
        // helper process called `elevate-shim.exe` that happens to live next to
        // us. elevate-shim.exe will be the one to call ShellExecute with the
        // args that we want (to elevate the given profile).
        //
        // We can't be the one to call ShellExecute ourselves. ShellExecute
        // requires that the calling process stays alive until the child is
        // spawned. However, in the case of something like `wt -p
        // AlwaysElevateMe`, then the original WT will try to ShellExecute a new
        // wt.exe (elevated) and immediately exit, preventing ShellExecute from
        // successfully spawning the elevated WT.

        std::filesystem::path exePath = wil::GetModuleFileNameW<std::wstring>(nullptr);
        exePath.replace_filename(L"elevate-shim.exe");

        // Build the commandline to pass to wt for this set of NewTerminalArgs
        auto cmdline{
            fmt::format(FMT_COMPILE(L"new-tab {}"), newTerminalArgs.ToCommandline())
        };

        wil::unique_process_information pi;
        STARTUPINFOW si{};
        si.cb = sizeof(si);

        LOG_IF_WIN32_BOOL_FALSE(CreateProcessW(exePath.c_str(),
                                               cmdline.data(),
                                               nullptr,
                                               nullptr,
                                               FALSE,
                                               0,
                                               nullptr,
                                               nullptr,
                                               &si,
                                               &pi));

        // TODO: GH#8592 - It may be useful to pop a Toast here in the original
        // Terminal window informing the user that the tab was opened in a new
        // window.
    }

    // Method Description:
    // - If the requested settings want us to elevate this new terminal
    //   instance, and we're not currently elevated, then open the new terminal
    //   as an elevated instance (using _OpenElevatedWT). Does nothing if we're
    //   already elevated, or if the control settings don't want to be elevated.
    // Arguments:
    // - newTerminalArgs: The NewTerminalArgs for this terminal instance
    // - controlSettings: The constructed TerminalSettingsCreateResult for this Terminal instance
    // - profile: The Profile we're using to launch this Terminal instance
    // Return Value:
    // - true iff we tossed this request to an elevated window. Callers can use
    //   this result to early-return if needed.
    bool TerminalPage::_maybeElevate(const NewTerminalArgs& newTerminalArgs,
                                     const Settings::TerminalSettingsCreateResult& controlSettings,
                                     const Profile& profile)
    {
        // When duplicating a tab there aren't any newTerminalArgs.
        if (!newTerminalArgs)
        {
            return false;
        }

        const auto defaultSettings = controlSettings.DefaultSettings();

        // If we don't even want to elevate we can return early.
        // If we're already elevated we can also return, because it doesn't get any more elevated than that.
        if (!defaultSettings->Elevate() || IsRunningElevated())
        {
            return false;
        }

        // Manually set the Profile of the NewTerminalArgs to the guid we've
        // resolved to. If there was a profile in the NewTerminalArgs, this
        // will be that profile's GUID. If there wasn't, then we'll use
        // whatever the default profile's GUID is.
        newTerminalArgs.Profile(::Microsoft::Console::Utils::GuidToString(profile.Guid()));
        newTerminalArgs.StartingDirectory(_evaluatePathForCwd(defaultSettings->StartingDirectory()));
        _OpenElevatedWT(newTerminalArgs);
        return true;
    }

    // Method Description:
    // - Handles the change of connection state.
    // If the connection state is failure show information bar suggesting to configure termination behavior
    // (unless user asked not to show this message again)
    // Arguments:
    // - sender: the ICoreState instance containing the connection state
    // Return Value:
    // - <none>
    safe_void_coroutine TerminalPage::_ConnectionStateChangedHandler(const IInspectable& sender, const IInspectable& /*args*/)
    {
        if (const auto coreState{ sender.try_as<winrt::Microsoft::Terminal::Control::ICoreState>() })
        {
            const auto newConnectionState = coreState.ConnectionState();
            const auto weak = get_weak();
            co_await wil::resume_foreground(Dispatcher());
            const auto strong = weak.get();
            if (!strong)
            {
                co_return;
            }

            _adjustProcessPriorityThrottled->Run();

            if (newConnectionState == ConnectionState::Failed && !_IsMessageDismissed(InfoBarMessage::CloseOnExitInfo))
            {
                if (const auto infoBar = FindName(L"CloseOnExitInfoBar").try_as<MUX::Controls::InfoBar>())
                {
                    infoBar.IsOpen(true);
                }
            }
        }
    }

    // Method Description:
    // - Persists the user's choice not to show information bar guiding to configure termination behavior.
    // Then hides this information buffer.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::_CloseOnExitInfoDismissHandler(const IInspectable& /*sender*/, const IInspectable& /*args*/) const
    {
        _DismissMessage(InfoBarMessage::CloseOnExitInfo);
        if (const auto infoBar = FindName(L"CloseOnExitInfoBar").try_as<MUX::Controls::InfoBar>())
        {
            infoBar.IsOpen(false);
        }
    }

    // Method Description:
    // - Persists the user's choice not to show information bar warning about "Touch keyboard and Handwriting Panel Service" disabled
    // Then hides this information buffer.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::_KeyboardServiceWarningInfoDismissHandler(const IInspectable& /*sender*/, const IInspectable& /*args*/) const
    {
        _DismissMessage(InfoBarMessage::KeyboardServiceWarning);
        if (const auto infoBar = FindName(L"KeyboardServiceWarningInfoBar").try_as<MUX::Controls::InfoBar>())
        {
            infoBar.IsOpen(false);
        }
    }

    // Method Description:
    // - Checks whether information bar message was dismissed earlier (in the application state)
    // Arguments:
    // - message: message to look for in the state
    // Return Value:
    // - true, if the message was dismissed
    bool TerminalPage::_IsMessageDismissed(const InfoBarMessage& message)
    {
        if (const auto dismissedMessages{ ApplicationState::SharedInstance().DismissedMessages() })
        {
            for (const auto& dismissedMessage : dismissedMessages)
            {
                if (dismissedMessage == message)
                {
                    return true;
                }
            }
        }
        return false;
    }

    // Method Description:
    // - Persists the user's choice to dismiss information bar message (in application state)
    // Arguments:
    // - message: message to dismiss
    // Return Value:
    // - <none>
    void TerminalPage::_DismissMessage(const InfoBarMessage& message)
    {
        const auto applicationState = ApplicationState::SharedInstance();
        std::vector<InfoBarMessage> messages;

        if (const auto values = applicationState.DismissedMessages())
        {
            messages.resize(values.Size());
            values.GetMany(0, messages);
        }

        if (std::none_of(messages.begin(), messages.end(), [&](const auto& m) { return m == message; }))
        {
            messages.emplace_back(message);
        }

        applicationState.DismissedMessages(std::move(messages));
    }

    void TerminalPage::_updateThemeColors()
    {
        _updateThemeColors(Windows::UI::ViewManagement::AccessibilitySettings{}.HighContrast());
    }

    void TerminalPage::_updateThemeColors(const bool highContrast)
    {
        if (_settings == nullptr)
        {
            return;
        }

        const auto theme = _settings.GlobalSettings().CurrentTheme();
        auto requestedTheme{ theme.RequestedTheme() };

        {
            _updatePaneResources(requestedTheme);

            for (const auto& tab : _tabs)
            {
                if (auto tabImpl{ _GetTabImpl(tab) })
                {
                    // The root pane will propagate the theme change to all its children.
                    if (const auto& rootPane{ tabImpl->GetRootPane() })
                    {
                        rootPane->UpdateResources(_paneResources);
                    }
                }
            }
        }

        const auto res = Application::Current().Resources();

        // High contrast must bypass explicit Light/Dark and custom tab-row backgrounds.
        const auto tabViewBackgroundKey = winrt::box_value(L"TabViewBackground");
        const auto backgroundSolidBrush = highContrast ?
                                              res.Lookup(box_value(L"SystemColorButtonFaceColorBrush")).as<Media::SolidColorBrush>() :
                                              ThemeLookup(res, requestedTheme, tabViewBackgroundKey).as<Media::SolidColorBrush>();

        til::color bgColor = backgroundSolidBrush.Color();

        Media::Brush terminalBrush{ nullptr };
        if (const auto tab{ _GetFocusedTabImpl() })
        {
            if (const auto& pane{ tab->GetActivePane() })
            {
                if (const auto& lastContent{ pane->GetLastFocusedContent() })
                {
                    terminalBrush = lastContent.BackgroundBrush();
                }
            }
        }

        // GH#19604: Get the theme's tabRow color to use as the acrylic tint.
        const auto tabRowBg{ theme.TabRow() ? (_activated ? theme.TabRow().Background() :
                                                            theme.TabRow().UnfocusedBackground()) :
                                              ThemeColor{ nullptr } };

        if (highContrast)
        {
            TitlebarBrush(backgroundSolidBrush);
        }
        else if (_settings.GlobalSettings().UseAcrylicInTabRow() && (_activated || _settings.GlobalSettings().EnableUnfocusedAcrylic()))
        {
            if (tabRowBg)
            {
                bgColor = ThemeColor::ColorFromBrush(tabRowBg.Evaluate(res, terminalBrush, true));
            }

            auto acrylicBrush = TitlebarBrush().try_as<Media::AcrylicBrush>();
            if (!acrylicBrush ||
                acrylicBrush.BackgroundSource() != Media::AcrylicBackgroundSource::Backdrop ||
                acrylicBrush.FallbackColor() != bgColor ||
                acrylicBrush.TintColor() != bgColor ||
                acrylicBrush.TintOpacity() != 0.5)
            {
                acrylicBrush = Media::AcrylicBrush();
                acrylicBrush.BackgroundSource(Media::AcrylicBackgroundSource::Backdrop);
                acrylicBrush.FallbackColor(bgColor);
                acrylicBrush.TintColor(bgColor);
                acrylicBrush.TintOpacity(0.5);
            }

            TitlebarBrush(acrylicBrush);
        }
        else if (tabRowBg)
        {
            const auto themeBrush{ tabRowBg.Evaluate(res, terminalBrush, true) };
            bgColor = ThemeColor::ColorFromBrush(themeBrush);
            // If the tab content returned nullptr for the terminalBrush, we
            // _don't_ want to use it as the tab row background. We want to just
            // use the default tab row background.
            TitlebarBrush(themeBrush ? themeBrush : backgroundSolidBrush);
        }
        else
        {
            // Nothing was set in the theme - fall back to our original `TabViewBackground` color.
            TitlebarBrush(backgroundSolidBrush);
        }

        _tabStrip.Background(TitlebarBrush());

        if (!_hasTitlebarHost)
        {
            _tabRow.Background(TitlebarBrush());
        }
        else
        {
            _tabRow.Background(Media::SolidColorBrush{ Windows::UI::Colors::Transparent() });
        }

        // Second: Update the colors of our individual TabViewItems. This
        // applies tab.background to the tabs via Tab::ThemeColor.
        //
        // Do this second, so that we already know the bgColor of the titlebar.
        {
            const auto tabBackground = theme.Tab() ? theme.Tab().Background() : nullptr;
            const auto tabUnfocusedBackground = theme.Tab() ? theme.Tab().UnfocusedBackground() : nullptr;
            for (const auto& tab : _tabs)
            {
                winrt::com_ptr<Tab> tabImpl;
                tabImpl.copy_from(winrt::get_self<Tab>(tab));
                tabImpl->ThemeColor(tabBackground, tabUnfocusedBackground, bgColor);
            }
        }
        // Update the new tab button to have better contrast with the new color.
        // In theory, it would be convenient to also change these for the
        // inactive tabs as well, but we're leaving that as a follow up.
        _SetNewTabButtonColor(bgColor, bgColor);

        // Third: the window frame. This is basically the same logic as the tab row background.
        // We'll set our `FrameBrush` property, for the window to later use.
        const auto windowTheme{ theme.Window() };
        if (auto windowFrame{ windowTheme ? (_activated ? windowTheme.Frame() :
                                                          windowTheme.UnfocusedFrame()) :
                                            ThemeColor{ nullptr } })
        {
            const auto themeBrush{ windowFrame.Evaluate(res, terminalBrush, true) };
            FrameBrush(themeBrush);
        }
        else
        {
            // Nothing was set in the theme - fall back to null. The window will
            // use that as an indication to use the default window frame.
            FrameBrush(nullptr);
        }
    }

    // Function Description:
    // - Attempts to load some XAML resources that Panes will need. This includes:
    //   * The Color they'll use for active Panes's borders - SystemAccentColor
    //   * The Brush they'll use for inactive Panes - TabViewBackground (to match the
    //     color of the titlebar)
    // Arguments:
    // - requestedTheme: this should be the currently active Theme for the app
    // Return Value:
    // - <none>
    void TerminalPage::_updatePaneResources(const winrt::Windows::UI::Xaml::ElementTheme& requestedTheme)
    {
        const auto res = Application::Current().Resources();
        const auto accentColorKey = winrt::box_value(L"SystemAccentColor");
        if (res.HasKey(accentColorKey))
        {
            const auto colorFromResources = ThemeLookup(res, requestedTheme, accentColorKey);
            // If SystemAccentColor is _not_ a Color for some reason, use
            // Transparent as the color, so we don't do this process again on
            // the next pane (by leaving s_focusedBorderBrush nullptr)
            auto actualColor = winrt::unbox_value_or<Color>(colorFromResources, Colors::Black());
            _paneResources.focusedBorderBrush = SolidColorBrush(actualColor);
        }
        else
        {
            // DON'T use Transparent here - if it's "Transparent", then it won't
            // be able to hittest for clicks, and then clicking on the border
            // will eat focus.
            _paneResources.focusedBorderBrush = SolidColorBrush{ Colors::Black() };
        }

        const auto unfocusedBorderBrushKey = winrt::box_value(L"UnfocusedBorderBrush");
        if (res.HasKey(unfocusedBorderBrushKey))
        {
            // MAKE SURE TO USE ThemeLookup, so that we get the correct resource for
            // the requestedTheme, not just the value from the resources (which
            // might not respect the settings' requested theme)
            auto obj = ThemeLookup(res, requestedTheme, unfocusedBorderBrushKey);
            _paneResources.unfocusedBorderBrush = obj.try_as<winrt::Windows::UI::Xaml::Media::SolidColorBrush>();
        }
        else
        {
            // DON'T use Transparent here - if it's "Transparent", then it won't
            // be able to hittest for clicks, and then clicking on the border
            // will eat focus.
            _paneResources.unfocusedBorderBrush = SolidColorBrush{ Colors::Black() };
        }

        const auto broadcastColorKey = winrt::box_value(L"BroadcastPaneBorderColor");
        if (res.HasKey(broadcastColorKey))
        {
            // MAKE SURE TO USE ThemeLookup
            auto obj = ThemeLookup(res, requestedTheme, broadcastColorKey);
            _paneResources.broadcastBorderBrush = obj.try_as<winrt::Windows::UI::Xaml::Media::SolidColorBrush>();
        }
        else
        {
            // DON'T use Transparent here - if it's "Transparent", then it won't
            // be able to hittest for clicks, and then clicking on the border
            // will eat focus.
            _paneResources.broadcastBorderBrush = SolidColorBrush{ Colors::Black() };
        }

    }

    void TerminalPage::_adjustProcessPriority() const
    {
        // Windowing is single-threaded, so this will not cause a race condition.
        static uint64_t s_lastUpdateHash{ 0 };
        static bool s_supported{ true };

        if (!s_supported || !_hostingHwnd.has_value())
        {
            return;
        }

        std::array<HANDLE, 32> processes;
        auto it = processes.begin();
        const auto end = processes.end();

        auto&& appendFromControl = [&](auto&& control) {
            if (it == end)
            {
                return;
            }
            if (control)
            {
                if (const auto conn{ control.Connection() })
                {
                    if (const auto pty{ conn.try_as<winrt::Microsoft::Terminal::TerminalConnection::ConptyConnection>() })
                    {
                        if (const uint64_t process{ pty.RootProcessHandle() }; process != 0)
                        {
                            *it++ = reinterpret_cast<HANDLE>(process);
                        }
                    }
                }
            }
        };

        auto&& appendFromTab = [&](auto&& tabImpl) {
            if (const auto pane{ tabImpl->GetRootPane() })
            {
                pane->WalkTree([&](auto&& child) {
                    if (const auto& control{ child->GetTerminalControl() })
                    {
                        appendFromControl(control);
                    }
                });
            }
        };

        if (!_activated)
        {
            // When a window is out of focus, we want to attach all of the processes
            // under it to the window so they all go into the background at the same time.
            for (auto&& tab : _tabs)
            {
                if (auto tabImpl{ _GetTabImpl(tab) })
                {
                    appendFromTab(tabImpl);
                }
            }
        }
        else
        {
            // When a window is in focus, propagate our foreground boost (if we have one)
            // to current all panes in the current tab.
            if (auto tabImpl{ _GetFocusedTabImpl() })
            {
                appendFromTab(tabImpl);
            }
        }

        const auto count{ gsl::narrow_cast<DWORD>(it - processes.begin()) };
        const auto hash = til::hash((void*)processes.data(), count * sizeof(HANDLE));

        if (hash == s_lastUpdateHash)
        {
            return;
        }

        s_lastUpdateHash = hash;
        const auto hr = TerminalTrySetWindowAssociatedProcesses(_hostingHwnd.value(), count, count ? processes.data() : nullptr);

        if (S_FALSE == hr)
        {
            // Don't bother trying again or logging. The wrapper tells us it's unsupported.
            s_supported = false;
            return;
        }

        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "CalledNewQoSAPI",
            TraceLoggingValue(reinterpret_cast<uintptr_t>(_hostingHwnd.value()), "hwnd"),
            TraceLoggingValue(count),
            TraceLoggingHResult(hr));
#ifdef _DEBUG
        OutputDebugStringW(fmt::format(FMT_COMPILE(L"Submitted {} processes to TerminalTrySetWindowAssociatedProcesses; return=0x{:08x}\n"), count, hr).c_str());
#endif
    }

    void TerminalPage::WindowActivated(const bool activated)
    {
        // Stash if we're activated. Use that when we reload
        // the settings, change active panes, etc.
        _activated = activated;
        _updateThemeColors();

        _adjustProcessPriorityThrottled->Run();

        if (const auto& tab{ _GetFocusedTabImpl() })
        {
            if (const auto status = tab->TabStatus();
                status && status.IsInputBroadcastActive())
            {
                tab->GetRootPane()->WalkTree([activated](const auto& p) {
                    if (const auto& control{ p->GetTerminalControl() })
                    {
                        control.CursorVisibility(activated ?
                                                     Microsoft::Terminal::Control::CursorDisplayState::Shown :
                                                     Microsoft::Terminal::Control::CursorDisplayState::Default);
                    }
                });
            }
        }
    }

    safe_void_coroutine TerminalPage::_ControlCompletionsChangedHandler(const IInspectable sender,
                                                                        const CompletionsChangedEventArgs args)
    {
        // This won't even get hit if the velocity flag is disabled - we gate
        // registering for the event based off of
        // Feature_ShellCompletions::IsEnabled back in _RegisterTerminalEvents

        // User must explicitly opt-in on Preview builds
        if (!_settings.GlobalSettings().EnableShellCompletionMenu())
        {
            co_return;
        }

        // Parse the json string into a collection of actions
        try
        {
            auto commandsCollection = Command::ParsePowerShellMenuComplete(args.MenuJson(),
                                                                           args.ReplacementLength());

            auto weakThis{ get_weak() };
            Dispatcher().RunAsync(CoreDispatcherPriority::Normal, [weakThis, commandsCollection, sender]() {
                // On the UI thread...
                if (const auto& page{ weakThis.get() })
                {
                    // Open the Suggestions UI with the commands from the control
                    page->_OpenSuggestions(sender.try_as<TermControl>(), commandsCollection, SuggestionsMode::Menu, L"");
                }
            });
        }
        CATCH_LOG();
    }

    void TerminalPage::_OpenSuggestions(
        const TermControl& sender,
        IVector<Command> commandsCollection,
        winrt::TerminalApp::SuggestionsMode mode,
        winrt::hstring filterText)

    {
        // ON THE UI THREAD
        assert(Dispatcher().HasThreadAccess());

        if (commandsCollection == nullptr)
        {
            return;
        }
        if (commandsCollection.Size() == 0)
        {
            if (const auto p = SuggestionsElement())
            {
                p.Visibility(Visibility::Collapsed);
            }
            return;
        }

        const auto& control{ sender ? sender : _GetActiveControl() };
        if (!control)
        {
            return;
        }

        const auto& sxnUi{ LoadSuggestionsUI() };

        const auto characterSize{ control.CharacterDimensions() };
        // This is in control-relative space. We'll need to convert it to page-relative space.
        const auto cursorPos{ control.CursorPositionInDips() };
        const auto controlTransform = control.TransformToVisual(this->Root());
        const auto realCursorPos{ controlTransform.TransformPoint({ cursorPos.X, cursorPos.Y }) }; // == controlTransform + cursorPos
        const Windows::Foundation::Size windowDimensions{ gsl::narrow_cast<float>(ActualWidth()), gsl::narrow_cast<float>(ActualHeight()) };

        sxnUi.Open(mode,
                   commandsCollection,
                   filterText,
                   realCursorPos,
                   windowDimensions,
                   characterSize.Height);
    }

    void TerminalPage::_PopulateContextMenu(const TermControl& control,
                                            const MUX::Controls::CommandBarFlyout& menu,
                                            const bool withSelection)
    {
        // withSelection can be used to add actions that only appear if there's
        // selected text, like "search the web"

        if (!control || !menu)
        {
            return;
        }

        // Helper lambda for dispatching an ActionAndArgs onto the
        // ShortcutActionDispatch. Used below to wire up each menu entry to the
        // respective action.

        auto weak = get_weak();
        auto makeCallback = [weak](const ActionAndArgs& actionAndArgs) {
            return [weak, actionAndArgs](auto&&, auto&&) {
                if (auto page{ weak.get() })
                {
                    page->_actionDispatch->DoAction(actionAndArgs);
                }
            };
        };

        auto makeItem = [&makeCallback](const winrt::hstring& label,
                                        const winrt::hstring& icon,
                                        const auto& action,
                                        auto& targetMenu) {
            AppBarButton button{};

            if (!icon.empty())
            {
                auto iconElement = UI::IconPathConverter::IconWUX(icon);
                Automation::AutomationProperties::SetAccessibilityView(iconElement, Automation::Peers::AccessibilityView::Raw);
                button.Icon(iconElement);
            }

            button.Label(label);
            button.Click(makeCallback(action));
            targetMenu.SecondaryCommands().Append(button);
        };

        auto makeMenuItem = [](const winrt::hstring& label,
                               const winrt::hstring& icon,
                               const auto& subMenu,
                               auto& targetMenu) {
            AppBarButton button{};

            if (!icon.empty())
            {
                auto iconElement = UI::IconPathConverter::IconWUX(icon);
                Automation::AutomationProperties::SetAccessibilityView(iconElement, Automation::Peers::AccessibilityView::Raw);
                button.Icon(iconElement);
            }

            button.Label(label);
            button.Flyout(subMenu);
            targetMenu.SecondaryCommands().Append(button);
        };

        auto makeContextItem = [&makeCallback](const winrt::hstring& label,
                                               const winrt::hstring& icon,
                                               const winrt::hstring& tooltip,
                                               const auto& action,
                                               const auto& subMenu,
                                               auto& targetMenu) {
            AppBarButton button{};

            if (!icon.empty())
            {
                auto iconElement = UI::IconPathConverter::IconWUX(icon);
                Automation::AutomationProperties::SetAccessibilityView(iconElement, Automation::Peers::AccessibilityView::Raw);
                button.Icon(iconElement);
            }

            button.Label(label);
            button.Click(makeCallback(action));
            WUX::Controls::ToolTipService::SetToolTip(button, box_value(tooltip));
            button.ContextFlyout(subMenu);
            targetMenu.SecondaryCommands().Append(button);
        };

        const auto focusedProfile = _GetFocusedTabImpl()->GetFocusedProfile();
        auto separatorItem = AppBarSeparator{};
        auto activeProfiles = _settings.ActiveProfiles();
        auto activeProfileCount = gsl::narrow_cast<int>(activeProfiles.Size());
        MUX::Controls::CommandBarFlyout splitPaneMenu{};

        // Wire up each item to the action that should be performed. By actually
        // connecting these to actions, we ensure the implementation is
        // consistent. This also leaves room for customizing this menu with
        // actions in the future.

        makeItem(RS_(L"DuplicateTabText"), L"\xF5ED", ActionAndArgs{ ShortcutAction::DuplicateTab, nullptr }, menu);

        const auto splitPaneRightText = RS_(L"SplitPaneRightText");
        const auto splitPaneDownText = RS_(L"SplitPaneDownText");
        const auto splitPaneUpText = RS_(L"SplitPaneUpText");
        const auto splitPaneLeftText = RS_(L"SplitPaneLeftText");
        const auto splitPaneToolTipText = RS_(L"SplitPaneToolTipText");
        makeItem(RS_(L"SplitPaneText"), L"\xF246",
                 ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Profile } }, splitPaneMenu);

        // GetFocusedProfile can return null if no child of the focused tab
        // was the last control to be focused (e.g. transient focus states).
        // Skip the "duplicate current pane" entries when that happens —
        // calling .Name()/.Icon() on a null IProfile crashes with AV in
        // consume_*<IProfile>::Icon().
        if (focusedProfile)
        {
            const auto focusedProfileName = focusedProfile.Name();
            const auto focusedProfileIcon = focusedProfile.Icon().Resolved();
            const auto splitPaneDuplicateText = RS_(L"SplitPaneDuplicateText") + L" " + focusedProfileName; // SplitPaneDuplicateText

            MUX::Controls::CommandBarFlyout splitPaneContextMenu{};
            makeItem(splitPaneRightText, focusedProfileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Duplicate, SplitDirection::Right, .5, nullptr } }, splitPaneContextMenu);
            makeItem(splitPaneDownText, focusedProfileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Duplicate, SplitDirection::Down, .5, nullptr } }, splitPaneContextMenu);
            makeItem(splitPaneUpText, focusedProfileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Duplicate, SplitDirection::Up, .5, nullptr } }, splitPaneContextMenu);
            makeItem(splitPaneLeftText, focusedProfileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Duplicate, SplitDirection::Left, .5, nullptr } }, splitPaneContextMenu);

            makeContextItem(splitPaneDuplicateText, focusedProfileIcon, splitPaneToolTipText, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Duplicate, SplitDirection::Automatic, .5, nullptr } }, splitPaneContextMenu, splitPaneMenu);

            // Separator between the "duplicate current" group and the per-profile list.
            splitPaneMenu.SecondaryCommands().Append(AppBarSeparator{});
        }

        for (auto profileIndex = 0; profileIndex < activeProfileCount; profileIndex++)
        {
            const auto profile = activeProfiles.GetAt(profileIndex);
            const auto profileName = profile.Name();
            const auto profileIcon = profile.Icon().Resolved();

            NewTerminalArgs args{};
            args.Profile(profileName);

            MUX::Controls::CommandBarFlyout splitPaneContextMenu{};
            makeItem(splitPaneRightText, profileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Manual, SplitDirection::Right, .5, args } }, splitPaneContextMenu);
            makeItem(splitPaneDownText, profileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Manual, SplitDirection::Down, .5, args } }, splitPaneContextMenu);
            makeItem(splitPaneUpText, profileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Manual, SplitDirection::Up, .5, args } }, splitPaneContextMenu);
            makeItem(splitPaneLeftText, profileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Manual, SplitDirection::Left, .5, args } }, splitPaneContextMenu);

            makeContextItem(profileName, profileIcon, splitPaneToolTipText, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Manual, SplitDirection::Automatic, .5, args } }, splitPaneContextMenu, splitPaneMenu);
        }

        makeMenuItem(RS_(L"SplitPaneText"), L"\xF246", splitPaneMenu, menu);

        // Only add pane-specific commands if there are multiple panes.
        if (_GetFocusedTabImpl()->GetLeafPaneCount() > 1)
        {
            MUX::Controls::CommandBarFlyout swapPaneMenu{};
            const auto rootPane = _GetFocusedTabImpl()->GetRootPane();
            const auto mruPanes = _GetFocusedTabImpl()->GetMruPanes();
            auto activePane = _GetFocusedTabImpl()->GetActivePane();
            rootPane->WalkTree([&](auto p) {
                if (const auto& c{ p->GetTerminalControl() })
                {
                    if (c == control)
                    {
                        activePane = p;
                    }
                }
            });

            if (auto neighbor = rootPane->NavigateDirection(activePane, FocusDirection::Down, mruPanes))
            {
                makeItem(RS_(L"SwapPaneDownText"), neighbor->GetProfile().Icon().Resolved(), ActionAndArgs{ ShortcutAction::SwapPane, SwapPaneArgs{ FocusDirection::Down } }, swapPaneMenu);
            }

            if (auto neighbor = rootPane->NavigateDirection(activePane, FocusDirection::Right, mruPanes))
            {
                makeItem(RS_(L"SwapPaneRightText"), neighbor->GetProfile().Icon().Resolved(), ActionAndArgs{ ShortcutAction::SwapPane, SwapPaneArgs{ FocusDirection::Right } }, swapPaneMenu);
            }

            if (auto neighbor = rootPane->NavigateDirection(activePane, FocusDirection::Up, mruPanes))
            {
                makeItem(RS_(L"SwapPaneUpText"), neighbor->GetProfile().Icon().Resolved(), ActionAndArgs{ ShortcutAction::SwapPane, SwapPaneArgs{ FocusDirection::Up } }, swapPaneMenu);
            }

            if (auto neighbor = rootPane->NavigateDirection(activePane, FocusDirection::Left, mruPanes))
            {
                makeItem(RS_(L"SwapPaneLeftText"), neighbor->GetProfile().Icon().Resolved(), ActionAndArgs{ ShortcutAction::SwapPane, SwapPaneArgs{ FocusDirection::Left } }, swapPaneMenu);
            }

            makeMenuItem(RS_(L"SwapPaneText"), L"\xF1CB", swapPaneMenu, menu);

            makeItem(RS_(L"TogglePaneZoomText"), L"\xE8A3", ActionAndArgs{ ShortcutAction::TogglePaneZoom, nullptr }, menu);
            makeItem(RS_(L"CloseOtherPanesText"), L"\xE89F", ActionAndArgs{ ShortcutAction::CloseOtherPanes, nullptr }, menu);
            if constexpr (PaneDismissActionsEnabled)
            {
                makeItem(RS_(L"PaneClose"), L"\xE89F", ActionAndArgs{ ShortcutAction::ClosePane, nullptr }, menu);
            }
        }

        if (control.ConnectionState() >= ConnectionState::Closed)
        {
            makeItem(RS_(L"RestartConnectionText"), L"\xE72C", ActionAndArgs{ ShortcutAction::RestartConnection, nullptr }, menu);
        }

        if (withSelection)
        {
            makeItem(RS_(L"SearchWebText"), L"\xF6FA", ActionAndArgs{ ShortcutAction::SearchForText, nullptr }, menu);
        }

        makeItem(RS_(L"TabClose"), L"\xE711", ActionAndArgs{ ShortcutAction::CloseTab, CloseTabArgs{ _GetFocusedTabIndex().value() } }, menu);
    }

    void TerminalPage::_PopulateQuickFixMenu(const TermControl& control,
                                             const Controls::MenuFlyout& menu)
    {
        if (!control || !menu)
        {
            return;
        }

        // Helper lambda for dispatching a SendInput ActionAndArgs onto the
        // ShortcutActionDispatch. Used below to wire up each menu entry to the
        // respective action. Then clear the quick fix menu.
        auto weak = get_weak();
        auto makeCallback = [weak](const hstring& suggestion) {
            return [weak, suggestion](auto&&, auto&&) {
                if (auto page{ weak.get() })
                {
                    const auto actionAndArgs = ActionAndArgs{ ShortcutAction::SendInput, SendInputArgs{ hstring{ L"\u0003" } + suggestion } };
                    page->_actionDispatch->DoAction(actionAndArgs);
                    if (auto ctrl = page->_GetActiveControl())
                    {
                        ctrl.ClearQuickFix();
                    }

                    TraceLoggingWrite(
                        g_hTerminalAppProvider,
                        "QuickFixSuggestionUsed",
                        TraceLoggingDescription("Event emitted when a winget suggestion from is used"),
                        TraceLoggingValue("QuickFixMenu", "Source"),
                        TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                        TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
                }
            };
        };

        // Wire up each item to the action that should be performed. By actually
        // connecting these to actions, we ensure the implementation is
        // consistent. This also leaves room for customizing this menu with
        // actions in the future.

        menu.Items().Clear();
        const auto quickFixes = control.CommandHistory().QuickFixes();
        for (const auto& qf : quickFixes)
        {
            MenuFlyoutItem item{};

            auto iconElement = UI::IconPathConverter::IconWUX(L"\ue74c");
            Automation::AutomationProperties::SetAccessibilityView(iconElement, Automation::Peers::AccessibilityView::Raw);
            item.Icon(iconElement);

            item.Text(qf);
            item.Click(makeCallback(qf));
            ToolTipService::SetToolTip(item, box_value(qf));
            menu.Items().Append(item);
        }
    }

    // Rebuild the workspace flyout contents. Called every time the flyout opens
    // so it reflects the current set of persisted workspaces.
    void TerminalPage::_PopulateWorkspaceFlyout()
    {
        if (!_workspaceFlyout)
        {
            return;
        }

        _workspaceFlyout.Items().Clear();

        // --- "Name / Rename this window" ---
        {
            MenuFlyoutItem item{};
            item.Text(_WindowProperties.WindowName().empty() ? RS_(L"NameThisWindowMenuItem") : RS_(L"RenameThisWindowMenuItem"));

            auto iconElement = UI::IconPathConverter::IconWUX(L"\uE8AC"); // Rename glyph
            Automation::AutomationProperties::SetAccessibilityView(iconElement, Automation::Peers::AccessibilityView::Raw);
            item.Icon(iconElement);

            item.Click([weakThis{ get_weak() }](auto&&, auto&&) {
                if (auto page{ weakThis.get() })
                {
                    page->_actionDispatch->DoAction(ActionAndArgs{ ShortcutAction::OpenWindowRenamer, nullptr });
                }
            });
            _workspaceFlyout.Items().Append(item);
        }

        // --- Gather open window info first so we can filter workspaces ---
        const auto windowListReq{ winrt::make<WindowListRequest>() };
        RequestWindowList.raise(*this, windowListReq);
        const auto windowEntries = windowListReq.Entries();

        std::set<winrt::hstring> openWindowNames;
        if (windowEntries)
        {
            for (const auto& entry : windowEntries)
            {
                const auto& name = entry.Name();
                if (!name.empty())
                {
                    openWindowNames.emplace(name);
                }
            }
        }

        // --- Saved workspaces section (only those not currently open) ---
        // Collect workspace names that aren't currently open so we can show
        // them both as top-level "open" items and inside the delete sub-menu.
        const auto workspaces = ApplicationState::SharedInstance().AllPersistedWorkspaces();
        if (workspaces && workspaces.Size() > 0)
        {
            bool addedSeparator = false;

            for (const auto& pair : workspaces)
            {
                const auto name = pair.Key();

                // Skip workspaces that correspond to a currently-open window.
                if (openWindowNames.contains(name))
                {
                    continue;
                }

                if (!addedSeparator)
                {
                    _workspaceFlyout.Items().Append(MenuFlyoutSeparator{});
                    addedSeparator = true;
                }

                MenuFlyoutItem item{};
                item.Text(name);

                auto iconElement = UI::IconPathConverter::IconWUX(L"\uE8F1"); // SwitchApps glyph
                Automation::AutomationProperties::SetAccessibilityView(iconElement, Automation::Peers::AccessibilityView::Raw);
                item.Icon(iconElement);

                item.Click([weakThis{ get_weak() }, name](auto&&, auto&&) {
                    if (auto page{ weakThis.get() })
                    {
                        page->_OpenWorkspaceWindow(name);
                    }
                });

                // Right-click to delete: attach a context flyout with a
                // "Delete workspace?" item that opens a confirmation dialog.
                {
                    WUX::Controls::MenuFlyout deleteFlyout{};
                    deleteFlyout.Placement(WUX::Controls::Primitives::FlyoutPlacementMode::BottomEdgeAlignedRight);

                    WUX::Controls::MenuFlyoutItem deleteItem{};
                    deleteItem.Text(RS_(L"DeleteWorkspaceMenuItem"));

                    auto trashIcon = UI::IconPathConverter::IconWUX(L"\xE74D"); // Delete  glyph

                    deleteItem.Click([weakThis{ get_weak() }, name](auto&&, auto&&) -> safe_void_coroutine {
                        auto page{ weakThis.get() };
                        if (!page)
                        {
                            co_return;
                        }

                        // Build and show a confirmation ContentDialog.
                        ContentDialog dialog{};
                        dialog.Title(winrt::box_value(winrt::hstring{ RS_fmt(L"ConfirmDeleteWorkspaceTitle", name) }));
                        dialog.Content(winrt::box_value(winrt::hstring{ RS_fmt(L"ConfirmDeleteWorkspaceBody", name) }));
                        dialog.PrimaryButtonText(RS_(L"ConfirmDeleteWorkspaceDelete"));
                        dialog.CloseButtonText(RS_(L"ConfirmDeleteWorkspaceCancel"));
                        dialog.DefaultButton(ContentDialogButton::Close);

                        if (auto presenter{ page->_dialogPresenter.get() })
                        {
                            const auto result = co_await presenter.ShowDialog(dialog);
                            // Re-check after co_await
                            page = weakThis.get();
                            if (!page)
                            {
                                co_return;
                            }
                            if (result == ContentDialogResult::Primary)
                            {
                                ApplicationState::SharedInstance().RemoveWorkspace(name);
                                page->_PopulateWorkspaceFlyout();
                            }
                        }
                    });

                    deleteFlyout.Items().Append(deleteItem);
                    WUX::Controls::Primitives::FlyoutBase::SetAttachedFlyout(item, deleteFlyout);
                    item.ContextRequested([item](auto&&, auto&&) {
                        WUX::Controls::Primitives::FlyoutBase::ShowAttachedFlyout(item);
                    });
                }

                _workspaceFlyout.Items().Append(item);
            }
        }

        // --- Open windows section ---
        if (windowEntries && windowEntries.Size() > 0)
        {
            _workspaceFlyout.Items().Append(MenuFlyoutSeparator{});

            const auto thisWindowId = _WindowProperties.WindowId();

            for (const auto& entry : windowEntries)
            {
                const auto id = entry.Id();
                const auto& name = entry.Name();

                winrt::hstring displayText;
                if (name.empty())
                {
                    displayText = winrt::hstring{ RS_fmt(L"WindowListUnnamedEntry", id) };
                }
                else
                {
                    displayText = winrt::hstring{ fmt::format(FMT_COMPILE(L"#{}: {}"), id, name) };
                }

                MenuFlyoutItem item{};
                item.Text(displayText);

                if (id == thisWindowId)
                {
                    auto iconElement = UI::IconPathConverter::IconWUX(L"\uE73E"); // CheckMark glyph
                    Automation::AutomationProperties::SetAccessibilityView(iconElement, Automation::Peers::AccessibilityView::Raw);
                    item.Icon(iconElement);
                    item.IsEnabled(false);
                }
                else
                {
                    auto iconElement = UI::IconPathConverter::IconWUX(L"\uE737"); // ChromeRestore glyph
                    Automation::AutomationProperties::SetAccessibilityView(iconElement, Automation::Peers::AccessibilityView::Raw);
                    item.Icon(iconElement);

                    item.Click([weakThis{ get_weak() }, id](auto&&, auto&&) {
                        if (auto page{ weakThis.get() })
                        {
                            page->SummonWindowByIdRequested.raise(*page, winrt::make<SummonWindowByIdRequestedArgs>(id));
                        }
                    });
                }

                _workspaceFlyout.Items().Append(item);
            }
        }
    }

    // Handler for our WindowProperties's PropertyChanged event. We'll use this
    // to pop the "Identify Window" toast when the user renames our window.
    void TerminalPage::_windowPropertyChanged(const IInspectable& /*sender*/, const WUX::Data::PropertyChangedEventArgs& args)
    {
        if (args.PropertyName() != L"WindowName")
        {
            return;
        }

        // Keep the workspace dropdown label in sync with the window name.
        // Use raw WindowName() so clearing the name hides the text.
        _tabRow.WorkspaceName(_WindowProperties.WindowName());

        // DON'T display the confirmation if this is the name we were
        // given on startup!
        if (_startupState == StartupState::Initialized)
        {
            IdentifyWindow();
        }
    }

    void TerminalPage::_onTabDragStarting(const winrt::Microsoft::UI::Xaml::Controls::TabView& sender,
                                          const winrt::Microsoft::UI::Xaml::Controls::TabViewTabDragStartingEventArgs& e)
    {
        if (_changingTabLayout || !_IsActiveTabControl(sender))
        {
            e.Cancel(true);
            return;
        }
        _OnTabDragStartingCore(e.Tab(), e.Data());
    }

    // Spec A §4.2: TabStrip's TabDragStarting uses custom args
    // (TabStripDragStartingEventArgs). Both wrappers unpack the TabViewItem +
    // DataPackage and dispatch to the shared core.
    void TerminalPage::_OnTabStripDragStarting(const winrt::Windows::Foundation::IInspectable& sender,
                                               const TerminalApp::TabStripDragStartingEventArgs& e)
    {
        if (_changingTabLayout ||
            !_IsActiveTabControl(sender) ||
            _IsCollapsedVerticalRail() ||
            _IsTabListPositionOperationBlocked())
        {
            e.Cancel(true);
            return;
        }
        _TabDragStarted(sender, nullptr);
        if (const auto tab = e.Tab())
        {
            _OnTabDragStartingCore(tab, e.Data());
        }
    }

    void TerminalPage::_OnTabDragStartingCore(const MUX::Controls::TabViewItem& eventTab,
                                              const winrt::Windows::ApplicationModel::DataTransfer::DataPackage& data)
    {
        // Get the tab impl from this event.
        const auto tabBase = _GetTabByTabViewItem(eventTab);
        if (!tabBase)
        {
            return;
        }
        winrt::com_ptr<Tab> tabImpl;
        tabImpl.copy_from(winrt::get_self<Tab>(tabBase));
        if (tabImpl)
        {
            // First: stash the tab we started dragging.
            // We're going to be asked for this.
            _stashed.draggedTab = tabImpl;

            // Stash the offset from where we started the drag to the
            // tab's origin. We'll use that offset in the future to help
            // position the dropped window.
            const auto xamlRoot = _isVerticalLayout ? _tabStrip.XamlRoot() : eventTab.XamlRoot();
            const auto rasterizationScale = xamlRoot ? xamlRoot.RasterizationScale() : 1.0;
            const auto inverseScale = 1.0f / static_cast<float>(rasterizationScale);
            POINT cursorPos;
            GetCursorPos(&cursorPos);
            ScreenToClient(*_hostingHwnd, &cursorPos);
            _stashed.dragOffset.X = cursorPos.x * inverseScale;
            _stashed.dragOffset.Y = cursorPos.y * inverseScale;

            // Into the DataPackage, let's stash our own window ID.
            const auto id{ _WindowProperties.WindowId() };

            // Get our PID
            const auto pid{ GetCurrentProcessId() };

            data.Properties().Insert(L"windowId", winrt::box_value(id));
            data.Properties().Insert(L"pid", winrt::box_value<uint32_t>(pid));
            data.RequestedOperation(DataPackageOperation::Move);

            // The next thing that will happen:
            //  * Another TerminalPage will get a TabStripDragOver, then get a
            //    TabStripDrop
            //    * This will be handled by the _other_ page asking the monarch
            //      to ask us to send our content to them.
            //  * We'll get a TabDroppedOutside to indicate that this tab was
            //    dropped _not_ on a TabView.
            //    * This will be handled by _onTabDroppedOutside, which will
            //      raise a MoveContent (to a new window) event.
        }
    }

    void TerminalPage::_onTabStripDragOver(const winrt::Windows::Foundation::IInspectable& sender,
                                           const winrt::Windows::UI::Xaml::DragEventArgs& e)
    {
        if (_changingTabLayout || !_IsActiveTabControl(sender))
        {
            e.AcceptedOperation(DataPackageOperation::None);
            return;
        }
        if (_IsCollapsedVerticalRail() || _IsTabListPositionOperationBlocked())
        {
            e.AcceptedOperation(DataPackageOperation::None);
            e.Handled(true);
            return;
        }

        // We must mark that we can accept the drag/drop. The system will never
        // call TabStripDrop on us if we don't indicate that we're willing.
        const auto& props{ e.DataView().Properties() };
        if (props.HasKey(L"windowId") &&
            props.HasKey(L"pid") &&
            (winrt::unbox_value_or<uint32_t>(props.TryLookup(L"pid"), 0u) == GetCurrentProcessId()))
        {
            e.AcceptedOperation(DataPackageOperation::Move);
        }

        // You may think to yourself, this is a great place to increase the
        // width of the TabView artificially, to make room for the new tab item.
        // However, we'll never get a message that the tab left the tab view
        // (without being dropped). So there's no good way to resize back down.
    }

    // Method Description:
    // - Called on the TARGET of a tab drag/drop. We'll unpack the DataPackage
    //   to find who the tab came from. We'll then ask the Monarch to ask the
    //   sender to move that tab to us.
    void TerminalPage::_onTabStripDrop(winrt::Windows::Foundation::IInspectable sender,
                                       winrt::Windows::UI::Xaml::DragEventArgs e)
    {
        if (_changingTabLayout ||
            !_IsActiveTabControl(sender) ||
            _IsCollapsedVerticalRail() ||
            _IsTabListPositionOperationBlocked())
        {
            e.AcceptedOperation(DataPackageOperation::None);
            e.Handled(true);
            return;
        }

        // Get the PID and make sure it is the same as ours.
        if (const auto& pidObj{ e.DataView().Properties().TryLookup(L"pid") })
        {
            const auto pid{ winrt::unbox_value_or<uint32_t>(pidObj, 0u) };
            if (pid != GetCurrentProcessId())
            {
                // The PID doesn't match ours. We can't handle this drop.
                return;
            }
        }
        else
        {
            // No PID? We can't handle this drop. Bail.
            return;
        }

        const auto& windowIdObj{ e.DataView().Properties().TryLookup(L"windowId") };
        if (windowIdObj == nullptr)
        {
            // No windowId? Bail.
            return;
        }
        const uint64_t src{ winrt::unbox_value<uint64_t>(windowIdObj) };

        // Figure out where in the tab strip we're dropping this tab. Add that
        // index to the request. This is largely taken from the WinUI sample
        // app.

        // First we need to get the position in the List to drop to.
        // Route the iteration + container lookup through the layout-aware
        // helpers so vertical strips (Spec A) compute drop indices correctly
        // on the Y axis. The container-cast is FrameworkElement so it works
        // for TabView (returns TabViewItem) and TabStrip (returns ListViewItem
        // wrapping the TabViewItem) alike.
        auto index = -1;
        const auto count = _tabItems().Size();
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto container = _isVerticalLayout ? _tabStrip.ContainerFromIndex(i) : _tabView.ContainerFromIndex(i);
            if (const auto& element{ container.try_as<winrt::Windows::UI::Xaml::FrameworkElement>() })
            {
                const auto pos = e.GetPosition(element);
                const auto axisPos = _isVerticalLayout ? pos.Y : pos.X;
                const auto axisDim = _isVerticalLayout ? element.ActualHeight() : element.ActualWidth();
                // If the drag point is on the near half of the item, insert here.
                if (axisPos < axisDim / 2)
                {
                    index = i;
                    break;
                }
            }
        }

        // ListView handles same-window vertical reordering internally. The
        // TabStrip synchronizes the resulting descriptor index back to the
        // canonical tab collections when the drag completes.
        if (_isVerticalLayout && src == _WindowProperties.WindowId())
        {
            e.AcceptedOperation(DataPackageOperation::Move);
            e.Handled(true);
            return;
        }

        // `this` is safe to use
        const auto request = winrt::make_self<RequestReceiveContentArgs>(src, _WindowProperties.WindowId(), index);

        // This will go up to the monarch, who will then dispatch the request
        // back down to the source TerminalPage, who will then perform a
        // RequestMoveContent to move their tab to us.
        RequestReceiveContent.raise(*this, *request);
    }

    // Method Description:
    // - This is called on the drag/drop SOURCE TerminalPage, when the monarch has
    //   requested that we send our tab to another window. We'll need to
    //   serialize the tab, and send it to the monarch, who will then send it to
    //   the destination window.
    // - Fortunately, sending the tab is basically just a MoveTab action, so we
    //   can largely reuse that.
    void TerminalPage::SendContentToOther(winrt::TerminalApp::RequestReceiveContentArgs args)
    {
        if (_IsCollapsedVerticalRail() || _IsTabListPositionOperationBlocked())
        {
            return;
        }

        // validate that we're the source window of the tab in this request
        if (args.SourceWindow() != _WindowProperties.WindowId())
        {
            return;
        }
        if (!_stashed.draggedTab)
        {
            return;
        }

        _sendDraggedTabToWindow(winrt::to_hstring(args.TargetWindow()), args.TabIndex(), std::nullopt);
    }

    void TerminalPage::_onTabDroppedOutside(winrt::IInspectable sender,
                                            winrt::MUX::Controls::TabViewTabDroppedOutsideEventArgs /*e*/)
    {
        if (_changingTabLayout || !_IsActiveTabControl(sender))
        {
            return;
        }
        _OnTabDroppedOutsideCore();
    }

    // Spec A §4.2: TabStrip's TabDroppedOutside uses custom args
    // (TabStripDroppedOutsideEventArgs); the body doesn't use them either.
    void TerminalPage::_OnTabStripDroppedOutside(const winrt::Windows::Foundation::IInspectable& sender,
                                                 const TerminalApp::TabStripDroppedOutsideEventArgs& /*e*/)
    {
        if (_changingTabLayout ||
            !_IsActiveTabControl(sender) ||
            _IsCollapsedVerticalRail() ||
            _IsTabListPositionOperationBlocked())
        {
            return;
        }
        _OnTabDroppedOutsideCore();
    }

    void TerminalPage::_OnTabDroppedOutsideCore()
    {
        // Get the current pointer point from the CoreWindow
        const auto& pointerPoint{ CoreWindow::GetForCurrentThread().PointerPosition() };

        // This is called when a tab FROM OUR WINDOW was dropped outside the
        // tabview. We already know which tab was being dragged. We'll just
        // invoke a moveTab action with the target window being -1. That will
        // force the creation of a new window.

        if (!_stashed.draggedTab)
        {
            return;
        }

        // We need to convert the pointer point to a point that we can use
        // to position the new window. We'll use the drag offset from before
        // so that the tab in the new window is positioned so that it's
        // basically still directly under the cursor.

        // -1 is the magic number for "new window"
        // 0 as the tab index, because we don't care. It's making a new window. It'll be the only tab.
        const winrt::Windows::Foundation::Point adjusted = {
            pointerPoint.X - _stashed.dragOffset.X,
            pointerPoint.Y - _stashed.dragOffset.Y,
        };
        _sendDraggedTabToWindow(winrt::hstring{ L"-1" }, 0, adjusted);
    }

    void TerminalPage::_sendDraggedTabToWindow(const winrt::hstring& windowId,
                                               const uint32_t tabIndex,
                                               std::optional<winrt::Windows::Foundation::Point> dragPoint)
    {
        const auto keepAlive = get_strong();
        auto startupActions = _stashed.draggedTab->BuildStartupActions(BuildStartupKind::Content);
        const auto tab = _stashed.draggedTab;
        _MoveContent(std::move(startupActions), windowId, tabIndex, tab, tab->GetRootPane(), dragPoint);
    }

    /// <summary>
    /// Creates a sub flyout menu for profile items in the split button menu that when clicked will show a menu item for
    /// Run as Administrator
    /// </summary>
    /// <param name="profileIndex">The index for the profileMenuItem</param>
    /// <returns>MenuFlyout that will show when the context is request on a profileMenuItem</returns>
    WUX::Controls::MenuFlyout TerminalPage::_CreateRunAsAdminFlyout(int profileIndex)
    {
        // Create the MenuFlyout and set its placement
        WUX::Controls::MenuFlyout profileMenuItemFlyout{};
        profileMenuItemFlyout.Placement(WUX::Controls::Primitives::FlyoutPlacementMode::BottomEdgeAlignedRight);

        // Create the menu item and an icon to use in the menu
        WUX::Controls::MenuFlyoutItem runAsAdminItem{};
        WUX::Controls::FontIcon adminShieldIcon{};

        adminShieldIcon.Glyph(L"\xEA18");
        adminShieldIcon.FontFamily(Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });

        runAsAdminItem.Icon(adminShieldIcon);
        runAsAdminItem.Text(RS_(L"RunAsAdminFlyout/Text"));

        // Click handler for the flyout item
        runAsAdminItem.Click([profileIndex, weakThis{ get_weak() }](auto&&, auto&&) {
            if (auto page{ weakThis.get() })
            {
                TraceLoggingWrite(
                    g_hTerminalAppProvider,
                    "NewTabMenuItemElevateSubmenuItemClicked",
                    TraceLoggingDescription("Event emitted when the elevate submenu item from the new tab menu is invoked"),
                    TraceLoggingValue(page->NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
                    TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                    TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

                NewTerminalArgs args{ profileIndex };
                args.Elevate(true);
                page->_OpenNewTerminalViaDropdown(args);
            }
        });

        profileMenuItemFlyout.Items().Append(runAsAdminItem);

        return profileMenuItemFlyout;
    }

    // ==== restored definitions (phase-2 gate repair) ====
    bool TerminalPage::_MovePane(MovePaneArgs args)
    {
        const auto keepAlive = get_strong();
        const auto tabIdx{ args.TabIndex() };
        const auto windowId{ args.Window() };

        auto focusedTab{ _GetFocusedTabImpl() };
        if (!focusedTab)
        {
            return false;
        }

        // If there was a windowId in the action, try to move it to the
        // specified window instead of moving it in our tab row.
        if (!windowId.empty())
        {
            if (const auto tabImpl{ _GetFocusedTabImpl() })
            {
                if (const auto pane{ tabImpl->GetActivePane() })
                {
                    _MoveContent(_buildPaneTransferActions(pane), windowId, tabIdx, tabImpl, pane);
                    return true;
                }
            }
        }

        // If we are trying to move from the current tab to the current tab do nothing.
        if (_GetFocusedTabIndex() == tabIdx)
        {
            return false;
        }

        // Moving the pane from the current tab might close it, so get the next
        // tab before its index changes.
        if (tabIdx < _tabs.Size())
        {
            auto targetTab = _GetTabImpl(_tabs.GetAt(tabIdx));
            if (!targetTab)
            {
                return false;
            }
            auto pane = focusedTab->DetachPane();
            targetTab->AttachPane(pane);
            _NotifyRestoredSessionBindings(targetTab);
            _SetFocusedTab(*targetTab);

            if (auto autoPeer = Automation::Peers::FrameworkElementAutomationPeer::FromElement(*this))
            {
                const auto tabTitle = targetTab->Title();
                autoPeer.RaiseNotificationEvent(Automation::Peers::AutomationNotificationKind::ActionCompleted,
                                                Automation::Peers::AutomationNotificationProcessing::ImportantMostRecent,
                                                RS_fmt(L"TerminalPage_PaneMovedAnnouncement_ExistingTab", tabTitle),
                                                L"TerminalPageMovePaneToExistingTab");
            }
        }
        else
        {
            auto pane = focusedTab->DetachPane();
            _CreateNewTabFromPane(pane);
            if (auto autoPeer = Automation::Peers::FrameworkElementAutomationPeer::FromElement(*this))
            {
                autoPeer.RaiseNotificationEvent(Automation::Peers::AutomationNotificationKind::ActionCompleted,
                                                Automation::Peers::AutomationNotificationProcessing::ImportantMostRecent,
                                                RS_(L"TerminalPage_PaneMovedAnnouncement_NewTab"),
                                                L"TerminalPageMovePaneToNewTab");
            }
        }

        return true;
    }

    bool TerminalPage::_RaiseProtocolEvent(std::string_view method, const Json::Value& params)
    {
        if (_receivingContentTransfer)
        {
            for (const auto key : { "tab_id", "new_tab_id" })
            {
                if (params[key].isString())
                {
                    const auto id = params[key].asString();
                    for (const auto& tab : _receivingContentTransfer->tabs)
                    {
                        if (id == winrt::to_string(tab->StableId()))
                        {
                            return false;
                        }
                    }
                }
            }
            if (params["pane_id"].isString() && _receivingContentTransfer->sessionIds.contains(params["pane_id"].asString()))
            {
                return false;
            }
        }
        Json::Value evt{ Json::objectValue };
        evt["type"] = "event";
        evt["method"] = std::string{ method };
        evt["params"] = params;

        Json::StreamWriterBuilder wb;
        wb["indentation"] = "";
        const auto eventTab = params["tab_id"].isString() ?
                                  _FindTabByStableId(winrt::to_hstring(params["tab_id"].asString())) :
                                  nullptr;
        if ((eventTab && !_GetTabIndex(*eventTab)) || _windowPanesShutdown)
        {
            winrt::get_self<implementation::ContentManager>(_manager)->DetachedSessionEvent.raise(
                _manager, winrt::to_hstring(Json::writeString(wb, evt)));
            return true;
        }
        ProtocolVtSequenceReceived.raise(
            *this,
            winrt::to_hstring(Json::writeString(wb, evt)));
        return true;
    }

    std::shared_ptr<Pane> TerminalPage::_SourceTerminalPaneForTab(const winrt::com_ptr<Tab>& tab, const bool requireVisible)
    {
        if (!tab)
        {
            return nullptr;
        }

        // Only terminal panes carry a profile and a working directory;
        // scratchpad-style content has neither.
        const auto isSourceCandidate = [](const std::shared_ptr<Pane>& pane) {
            return pane &&
                   pane->GetContent().try_as<TerminalApp::TerminalPaneContent>() != nullptr;
        };

        const auto activePane = tab->GetActivePane();
        if (!requireVisible && isSourceCandidate(activePane))
        {
            return activePane;
        }

        const auto rootPane = tab->GetRootPane();
        if (!rootPane)
        {
            return nullptr;
        }

        std::shared_ptr<Pane> sourcePane{ nullptr };
        rootPane->WalkTree([&](const auto& pane) {
            if (!isSourceCandidate(pane))
            {
                return false;
            }
            if (pane == activePane)
            {
                sourcePane = pane;
                return true;
            }
            if (!sourcePane)
            {
                sourcePane = pane;
            }
            return false;
        },
                           requireVisible);
        return sourcePane;
    }

    TermControl TerminalPage::_CreateNewControlAndContent(const Settings::TerminalSettingsCreateResult& settings, const ITerminalConnection& connection)
    {
        // Do any initialization that needs to apply to _every_ TermControl we
        // create here.
        const auto content = winrt::get_self<ContentManager>(_manager)->CreateCore(
            *settings.DefaultSettings(), settings.UnfocusedSettings().try_as<IControlAppearance>(), connection);
        const TermControl control{ content };
        return _SetupControl(control);
    }

    winrt::hstring TerminalPage::_ResolveSidebarHistoryIconPath(const TerminalApp::TabStripHistoryItem& /*item*/)
    {
        return L"ms-appx:///AgentIcons/generic.svg";
    }

    void TerminalPage::_CompleteInteractiveResumeBinding(
        const std::string_view /*paneId*/,
        const std::string_view /*tabId*/)
    {
        // Interactive resume binding was removed with the agent phase-down.
    }

    void TerminalPage::_NotifyPanesClosing(const std::shared_ptr<Pane>& rootPane)
    {
        if (!rootPane)
        {
            return;
        }
        rootPane->WalkTree([this](const std::shared_ptr<Pane>& p) -> void {
            if (!p)
            {
                return;
            }
            const auto control = p->GetTerminalControl();
            if (!control)
            {
                return;
            }
            const auto paneIdStr = _FindSessionIdForControl(control);
            if (paneIdStr.empty())
            {
                return;
            }
            if (_receivingContentTransfer && _receivingContentTransfer->sessionIds.contains(paneIdStr))
            {
                return;
            }
            const auto stateStr = control.ConnectionState() == ConnectionState::Failed ? "failed" : "closed";
            std::optional<bool> processStarted;
            if (control.ConnectionState() == ConnectionState::Failed)
            {
                if (const auto connection = control.Connection().try_as<ConptyConnection>())
                {
                    processStarted = connection.ProcessStarted();
                }
            }
            // Failure evidence must reach the owner before removal clears it,
            // even when teardown beats the queued connection-state callback.
            _TryRaiseTerminalEndStateEvent(paneIdStr, stateStr, _FindTabIdForSessionId(paneIdStr), processStarted);
        });
    }

    void TerminalPage::_NotifyRestoredSessionBindings(const winrt::com_ptr<Tab>& tab)
    {
        // Call only after attachment: a subscribed helper may immediately
        // request replay, which resolves the binding through the tab pane tree.
        if (const auto root = tab->GetRootPane())
        {
            _ReplayRestoredSessionBindings(tab, /*helperSubscribed*/ false);
            for (const auto& [paneId, binding] : _pendingRestoredSessionBindings)
            {
                if (root->FindPaneBySessionId(paneId))
                {
                    Json::Value params;
                    params["tab_id"] = winrt::to_string(tab->StableId());
                    params["window_id"] = std::to_string(_WindowProperties.WindowId());
                    _RaiseProtocolEvent("restore_bindings_available", params);
                    return;
                }
            }
        }
    }

    void TerminalPage::_RefreshTabUnreadActivity(Tab& /*tab*/)
    {
        // Unread-activity badges were removed with the agent phase-down.
    }

    void TerminalPage::_ReplayRestoredSessionBindings(const winrt::com_ptr<Tab>& tab, const bool helperSubscribed)
    {
        if (!helperSubscribed && _pendingRestoredSessionBindings.empty())
        {
            return;
        }
        // Startup yields between panes. A restored helper can subscribe before
        // the remaining shell panes of its tab have been created.
        if (helperSubscribed && _startupActionReplayDepth > 0)
        {
            _tabsAwaitingRestoredBindings.insert(tab->StableId());
            return;
        }
        const auto root = tab->GetRootPane();
        if (!root)
        {
            return;
        }
        for (auto it = _pendingRestoredSessionBindings.begin(); it != _pendingRestoredSessionBindings.end();)
        {
            if (!root->FindPaneBySessionId(it->first))
            {
                ++it;
                continue;
            }
            Json::Value params;
            params["pane_id"] = winrt::to_string(::Microsoft::Console::Utils::GuidToPlainString(it->first));
            params["agent_session_id"] = winrt::to_string(it->second.sessionId);
            params["cwd"] = winrt::to_string(it->second.cwd);
            if (!it->second.backend.empty())
            {
                params["wsl_distro"] = winrt::to_string(it->second.backend);
            }
            params["tab_id"] = winrt::to_string(tab->StableId());
            params["window_id"] = std::to_string(_WindowProperties.WindowId());
            it->second.helperReplayed = true;
            it = _pendingRestoredSessionBindings.erase(it);
            _RaiseProtocolEvent("session_born_bound", params);
        }
    }

    void TerminalPage::_updateAllTabCloseButtons()
    {
        // Update the state of the CloseButtonOverlayMode property of
        // our TabView, to match the tab.showCloseButton property in the theme.
        //
        // Also update every tab IsClosable state to match the same property.
        const auto theme = _settings.GlobalSettings().CurrentTheme();
        const auto visibility = (theme && theme.Tab()) ?
                                    theme.Tab().ShowCloseButton() :
                                    Settings::Model::TabCloseButtonVisibility::Always;

        _tabItemMiddleClickHookEnabled = visibility == Settings::Model::TabCloseButtonVisibility::Never;

        for (const auto& tab : _tabs)
        {
            tab.CloseButtonVisibility(visibility);
            if (_isVerticalLayout)
            {
                winrt::get_self<implementation::TabStrip>(_tabStrip)->PrepareTabItem(tab.TabViewItem());
            }
        }

        switch (visibility)
        {
        case Settings::Model::TabCloseButtonVisibility::Never:
            _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::Auto);
            break;
        case Settings::Model::TabCloseButtonVisibility::Hover:
            _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::OnPointerOver);
            break;
        case Settings::Model::TabCloseButtonVisibility::ActiveOnly:
        default:
            _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::Always);
            break;
        }
    }

    Windows::Foundation::IAsyncOperation<hstring> TerminalPage::CreateNativeProfileResumeTab(hstring /*eventJson*/)
    {
        auto strong = get_strong();
        co_await wil::resume_foreground(Dispatcher());

        Json::Value receipt;
        receipt["success"] = false;
        receipt["error"] = "Native profile resume is disabled.";
        Json::StreamWriterBuilder writer;
        writer["indentation"] = "";
        co_return winrt::to_hstring(Json::writeString(writer, receipt));
    }

    void TerminalPage::OnAutofixStateChanged(hstring /*eventJson*/)
    {
        // Autofix pills were removed with the agent phase-down.
    }

    void TerminalPage::OnSessionRegistryChanged(hstring /*eventJson*/)
    {
        // Keep the sidebar history fresh; the registry delta-apply path
        // was removed with the agent phase-down.
        _RequestSidebarHistoryRefresh(false);
    }

    void TerminalPage::OnVerifiedNativeHook(hstring /*eventJson*/, const winrt::guid /*paneId*/, const uint64_t /*rootProcessHandle*/)
    {
        // Verified-native-hook receipts were removed with the agent phase-down.
    }
}
#include "LaunchPositionRequest.g.cpp"
#include "WindowListEntry.g.cpp"
#include "WindowListRequest.g.cpp"
#include "RenameWindowRequestedArgs.g.cpp"
#include "OpenWindowRequestedArgs.g.cpp"
#include "RequestMoveContentArgs.g.cpp"
#include "TerminalPage.g.cpp"

