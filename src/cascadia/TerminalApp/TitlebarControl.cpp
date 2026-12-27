// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.
//
// Implementation of the TitlebarControl class
//

#include "pch.h"

#include "TitlebarControl.h"
#include "../../types/inc/ColorFix.hpp"
#include <winrt/Windows.UI.Xaml.Interop.h>

#include "TitlebarControl.g.cpp"

using namespace winrt::Windows::UI::Xaml;

namespace winrt::TerminalApp::implementation
{
    TitlebarControl::TitlebarControl(uint64_t handle) :
        _window{ reinterpret_cast<HWND>(handle) }
    {
        InitializeComponent();

        // Register our event handlers on the MMC buttons.
        MinMaxCloseControl().MinimizeClick({ this, &TitlebarControl::Minimize_Click });
        MinMaxCloseControl().MaximizeClick({ this, &TitlebarControl::Maximize_Click });
        MinMaxCloseControl().CloseClick({ this, &TitlebarControl::Close_Click });

        // agentrail: let the host re-punch the chrome-buttons drag-region
        // hole whenever the group's size settles or changes.
        ChromeButtonsPanel().SizeChanged([weakThis = get_weak()](auto&&, auto&&) {
            if (auto self{ weakThis.get() })
            {
                self->ChromeButtonsLayoutChanged.raise(*self, nullptr);
            }
        });

        // Listen for changes to the Background. If the Background changes,
        // we'll want to manually adjust the RequestedTheme of our caption
        // buttons, so the foreground stands out against whatever BG color was
        // selected for us.
        //
        // This is how you register a PropertyChanged event for the Background
        // property of a Grid. The Background property is defined in the base
        // class Panel.
        const auto bgProperty{ winrt::Windows::UI::Xaml::Controls::Panel::BackgroundProperty() };
        RegisterPropertyChangedCallback(bgProperty, [weakThis = get_weak(), bgProperty](auto& /*sender*/, auto& e) {
            if (auto self{ weakThis.get() })
            {
                if (e == bgProperty)
                {
                    self->_backgroundChanged(self->Background());
                }
            }
        });
    }

    float TitlebarControl::CaptionButtonWidth()
    {
        // Divide by three, since we know there are only three buttons. When
        // Windows 12 comes along and adds another, we can update this /s
        const auto minMaxCloseWidth = MinMaxCloseControl().ActualWidth();
        return static_cast<float>(minMaxCloseWidth) / 3.0f;
    }

    bool TitlebarControl::Focused()
    {
        return MinMaxCloseControl().Focused();
    }

    void TitlebarControl::Focused(bool focused)
    {
        MinMaxCloseControl().Focused(focused);
    }

    IInspectable TitlebarControl::Content()
    {
        return ContentRoot().Content();
    }

    void TitlebarControl::Content(IInspectable content)
    {
        ContentRoot().Content(content);
    }

    // Method Description:
    // - agentrail Task 4: adopt a TextBlock owned by the hosted chrome
    //   content (the vertical rail's active-tab title readout) into column 1
    //   of this grid, so the readout spans the full remaining titlebar width
    //   and ellipsizes at the caption buttons instead of overflowing the
    //   rail-width chrome row. Detaches it from any previous parent first;
    //   safe to call repeatedly (e.g. on every SetTitlebarContent).
    void TitlebarControl::HostExternalTitleText(const winrt::Windows::UI::Xaml::FrameworkElement& content)
    {
        if (!content)
        {
            return;
        }
        std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
        // The hosted chrome can still be DISCONNECTED here (the titlebar island
        // may not have loaded yet), and walking a disconnected XAML tree is
        // unsafe. Queue the content; walk + adopt when it enters a live tree.
        _pendingAdoptContent = content;
        if (_pendingAdoptLoadedToken.value != 0)
        {
            content.Loaded(_pendingAdoptLoadedToken);
        }
        _pendingAdoptLoadedToken = content.Loaded({ get_weak(), &TitlebarControl::_PendingContentLoaded });
        log << L"ADOPT-WAIT-LOADED\n";
    }

    void TitlebarControl::_PendingContentLoaded(const winrt::Windows::Foundation::IInspectable& sender,
                                                const winrt::Windows::UI::Xaml::RoutedEventArgs& /*args*/)
    {
        if (!get_weak().get())
        {
            return;
        }
        if (const auto fe = sender.try_as<winrt::Windows::UI::Xaml::FrameworkElement>())
        {
            fe.Loaded(_pendingAdoptLoadedToken);
            _pendingAdoptLoadedToken = {};
        }
        _AdoptPendingTitle();
    }

    winrt::Windows::UI::Xaml::Controls::TextBlock TitlebarControl::_FindTaggedTitleText(const winrt::Windows::UI::Xaml::DependencyObject& root)
    {
        if (!root)
        {
            return nullptr;
        }
        const auto count = Media::VisualTreeHelper::GetChildrenCount(root);
        for (int32_t i = 0; i < count; ++i)
        {
            auto child = Media::VisualTreeHelper::GetChild(root, i);
            if (auto textBlock = child.try_as<winrt::Windows::UI::Xaml::Controls::TextBlock>())
            {
                const auto tag = textBlock.Tag();
                if (tag && winrt::unbox_value_or<winrt::hstring>(tag, L"") == L"ActiveTabTitleReadout")
                {
                    return textBlock;
                }
            }
            if (auto nested = _FindTaggedTitleText(child))
            {
                return nested;
            }
        }
        return nullptr;
    }

    void TitlebarControl::_AdoptPendingTitle()
    {
        const auto content = _pendingAdoptContent;
        _pendingAdoptContent = { nullptr };
        if (!content)
        {
            return;
        }
        std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
        const auto text = _FindTaggedTitleText(content);
        if (!text)
        {
            // No tagged readout in the new content (e.g. horizontal tab row):
            // the chrome is un-hosted, so restore any adopted title to it.
            if (_adoptedTitle)
            {
                _RestoreAdoptedTitle();
            }
            else
            {
                log << L"ADOPT-NOT-FOUND\n";
            }
            return;
        }
        // If a different readout is currently adopted, put it back first.
        if (_adoptedTitle && _adoptedTitle != text)
        {
            _RestoreAdoptedTitle();
        }
        // Detach the readout from its chrome container (it is connected now).
        bool detached = false;
        auto detachFrom = [&](const winrt::Windows::UI::Xaml::DependencyObject& container) {
            if (detached || !container)
            {
                return;
            }
            if (const auto panel = container.try_as<winrt::Windows::UI::Xaml::Controls::Panel>())
            {
                uint32_t oldIndex{ 0 };
                if (panel.Children().IndexOf(text, oldIndex))
                {
                    _adoptedOriginalParent = panel;
                    _adoptedOriginalIndex = oldIndex;
                    panel.Children().RemoveAt(oldIndex);
                    detached = true;
                }
            }
        };
        detachFrom(text.Parent());
        if (!detached)
        {
            detachFrom(Media::VisualTreeHelper::GetParent(text));
        }
        if (!detached)
        {
            log << L"ADOPT-ABORT could-not-detach parent="
                << (text.Parent() ? winrt::get_class_name(text.Parent()).c_str() : L"null") << L"\n";
            return;
        }
        winrt::Windows::UI::Xaml::Controls::Grid::SetColumn(text, 1);
        text.Margin(winrt::Windows::UI::Xaml::Thickness{ 8, 0, 0, 0 });
        text.VerticalAlignment(winrt::Windows::UI::Xaml::VerticalAlignment::Center);
        Children().Append(text);
        _adoptedTitle = text;
        // agentrail sidebar-side: place per the current rail side (col1/right
        // margin in the default left-rail layout; col0/left margin when the
        // rail sits on the right).
        _PlaceAdoptedReadout();
        log << L"ADOPTED\n";
    }

    void TitlebarControl::SetRailSide(const bool railOnRight)
    {
        if (_railOnRight == railOnRight)
        {
            return;
        }
        _railOnRight = railOnRight;
        // Reflow: left rail  = [Auto chrome][* readout/drag][Auto captions]
        //         right rail = [* readout/drag][Auto chrome][Auto captions]
        const auto starLength = GridLengthHelper::FromValueAndType(1, GridUnitType::Star);
        const auto autoLength = GridLengthHelper::Auto();
        auto definitions = ColumnDefinitions();
        definitions.GetAt(0).Width(railOnRight ? starLength : autoLength);
        definitions.GetAt(1).Width(railOnRight ? autoLength : starLength);
        Controls::Grid::SetColumn(ContentRoot(), railOnRight ? 1 : 0);
        Controls::Grid::SetColumn(DragBar(), railOnRight ? 0 : 1);
        SetRailSideButtonGlyph(railOnRight);
        _PlaceAdoptedReadout();
    }

    // agentrail: point the ⇄ button where the rail would move to.
    void TitlebarControl::SetRailSideButtonGlyph(const bool railOnRight)
    {
        if (RailSideButton())
        {
            RailSideButton().Content(winrt::box_value(railOnRight ? L"\uE76B" : L"\uE76C"));
        }
    }

    void TitlebarControl::SetVerticalChromeButtonsVisible(const bool visible)
    {
        const auto visibility = visible ? Visibility::Visible : Visibility::Collapsed;
        if (RailSideButton())
        {
            RailSideButton().Visibility(visibility);
        }
        if (RailCollapseButton())
        {
            RailCollapseButton().Visibility(visibility);
        }
        if (SecondaryToggleButton())
        {
            SecondaryToggleButton().Visibility(visibility);
        }
    }

    winrt::Windows::Foundation::Rect TitlebarControl::ChromeButtonsRect()
    {
        // Bounds of the ⇄/◧/▭ group relative to this control, spanning from
        // the left edge of RailSideButton to the right edge of
        // SecondaryToggleButton. Empty when the buttons are hidden
        // (horizontal layout) so the window can skip the drag-region hole.
        // MinMaxCloseControl stays covered by the drag bar so Snap Layouts
        // (HTMAXBUTTON) keep working.
        try
        {
            const auto first = RailSideButton();
            const auto last = SecondaryToggleButton();
            if (!first || !last || first.Visibility() != Visibility::Visible || last.Visibility() != Visibility::Visible || first.ActualWidth() <= 0)
            {
                std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
                log << L"CHROME-RECT empty vis=" << (first ? (first.Visibility() == Visibility::Visible ? 1 : 0) : -1)
                    << L" w=" << (first ? first.ActualWidth() : -1.0) << L"\n";
                return {};
            }
            const auto topLeft = first.TransformToVisual(*this).TransformPoint(winrt::Windows::Foundation::Point{ 0.0f, 0.0f });
            const auto bottomRight = last.TransformToVisual(*this).TransformPoint(winrt::Windows::Foundation::Point{ static_cast<float>(last.ActualWidth()), static_cast<float>(last.ActualHeight()) });
            const winrt::Windows::Foundation::Rect rect{
                topLeft.X,
                topLeft.Y,
                bottomRight.X - topLeft.X,
                bottomRight.Y - topLeft.Y
            };
            std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
            log << L"CHROME-RECT " << rect.X << L"," << rect.Y << L" " << rect.Width << L"x" << rect.Height << L"\n";
            return rect;
        }
        catch (...)
        {
            std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
            log << L"CHROME-RECT exception\n";
            return {};
        }
    }

    void TitlebarControl::RailSide_Click(const winrt::Windows::Foundation::IInspectable&, const winrt::Windows::UI::Xaml::RoutedEventArgs&)
    {
        std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
        log << L"RAILSIDE-CLICK\n";
        RailSideRequested.raise(*this, nullptr);
    }

    void TitlebarControl::RailCollapse_Click(const winrt::Windows::Foundation::IInspectable&, const winrt::Windows::UI::Xaml::RoutedEventArgs&)
    {
        std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
        log << L"RAILCOLLAPSE-CLICK\n";
        RailCollapseRequested.raise(*this, nullptr);
    }

    void TitlebarControl::SecondaryToggle_Click(const winrt::Windows::Foundation::IInspectable&, const winrt::Windows::UI::Xaml::RoutedEventArgs&)
    {
        std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
        log << L"SECTOGGLE-CLICK\n";
        SecondaryToggleRequested.raise(*this, nullptr);
    }

    void TitlebarControl::_PlaceAdoptedReadout()
    {
        if (!_adoptedTitle)
        {
            return;
        }
        Controls::Grid::SetColumn(_adoptedTitle, _railOnRight ? 0 : 1);
        _adoptedTitle.Margin(_railOnRight ? Thickness{ 0, 0, 8, 0 } : Thickness{ 8, 0, 0, 0 });
    }

    void TitlebarControl::_RestoreAdoptedTitle()
    {
        const auto text = _adoptedTitle;
        _adoptedTitle = { nullptr };
        std::wofstream log{ L"C:\\Users\\zhouchi\\AppData\\Local\\Temp\\agentrail-titlebar.log", std::ios_base::app };
        if (!text)
        {
            return;
        }
        // Remove it from this grid.
        uint32_t curIndex{ 0 };
        if (Children().IndexOf(text, curIndex))
        {
            Children().RemoveAt(curIndex);
        }
        if (_adoptedOriginalParent)
        {
            const auto index = std::min(_adoptedOriginalIndex, _adoptedOriginalParent.Children().Size());
            _adoptedOriginalParent.Children().InsertAt(index, text);
            log << L"RESTORED\n";
        }
        else
        {
            log << L"RESTORE-ABORT no-original-parent\n";
        }
        _adoptedOriginalParent = { nullptr };
        _adoptedOriginalIndex = 0;
    }

    DependencyProperty TitlebarControl::ContentDragAreaProperty()
    {
        static const auto property = DependencyProperty::RegisterAttached(
            L"ContentDragArea",
            winrt::xaml_typename<FrameworkElement>(),
            winrt::xaml_typename<TerminalApp::TitlebarControl>(),
            PropertyMetadata{ nullptr });
        return property;
    }

    FrameworkElement TitlebarControl::GetContentDragArea(const DependencyObject& target)
    {
        return target.GetValue(ContentDragAreaProperty()).try_as<FrameworkElement>();
    }

    void TitlebarControl::SetContentDragArea(const DependencyObject& target, const FrameworkElement& value)
    {
        target.SetValue(ContentDragAreaProperty(), value);
    }

    void TitlebarControl::Root_SizeChanged(const IInspectable& /*sender*/,
                                           const Windows::UI::Xaml::SizeChangedEventArgs& /*e*/)
    {
        const auto windowWidth = ActualWidth();
        const auto minMaxCloseWidth = MinMaxCloseControl().ActualWidth();
        const auto dragBarMinWidth = DragBar().MinWidth();
        const auto maxWidth = windowWidth - minMaxCloseWidth - dragBarMinWidth;
        // Only set our MaxWidth if it's greater than 0. Setting it to a
        // negative value will cause a crash.
        if (maxWidth >= 0)
        {
            ContentRoot().MaxWidth(maxWidth);
        }
    }

    void TitlebarControl::FullscreenChanged(const bool fullscreen)
    {
        MinMaxCloseControl().Visibility(fullscreen ? Visibility::Collapsed : Visibility::Visible);
    }

    void TitlebarControl::_OnMaximizeOrRestore(byte flag)
    {
        POINT point1 = {};
        ::GetCursorPos(&point1);
        const auto lParam = MAKELPARAM(point1.x, point1.y);
        WINDOWPLACEMENT placement = { sizeof(placement) };
        ::GetWindowPlacement(_window, &placement);
        if (placement.showCmd == SW_SHOWNORMAL)
        {
            ::PostMessage(_window, WM_SYSCOMMAND, SC_MAXIMIZE | flag, lParam);
        }
        else if (placement.showCmd == SW_SHOWMAXIMIZED)
        {
            ::PostMessage(_window, WM_SYSCOMMAND, SC_RESTORE | flag, lParam);
        }
    }

    void TitlebarControl::Maximize_Click(const winrt::Windows::Foundation::IInspectable& /*sender*/, const winrt::Windows::UI::Xaml::RoutedEventArgs& /*e*/)
    {
        _OnMaximizeOrRestore(HTMAXBUTTON);
    }

    void TitlebarControl::DragBar_DoubleTapped(const winrt::Windows::Foundation::IInspectable& /*sender*/, const winrt::Windows::UI::Xaml::Input::DoubleTappedRoutedEventArgs& /*e*/)
    {
        _OnMaximizeOrRestore(HTCAPTION);
    }

    void TitlebarControl::Minimize_Click(const winrt::Windows::Foundation::IInspectable& /*sender*/, const winrt::Windows::UI::Xaml::RoutedEventArgs& /*e*/)
    {
        if (_window)
        {
            ::PostMessage(_window, WM_SYSCOMMAND, SC_MINIMIZE | HTMINBUTTON, 0);
        }
    }

    void TitlebarControl::Close_Click(const winrt::Windows::Foundation::IInspectable& /*sender*/, const winrt::Windows::UI::Xaml::RoutedEventArgs& /*e*/)
    {
        ::PostMessage(_window, WM_SYSCOMMAND, SC_CLOSE, 0);
    }

    void TitlebarControl::SetWindowVisualState(WindowVisualState visualState)
    {
        MinMaxCloseControl().SetWindowVisualState(visualState);
    }

    // GH#9443: HoverButton, PressButton, ClickButton and ReleaseButtons are all
    // used to manually interact with the buttons, in the same way that XAML
    // would normally send events.

    void TitlebarControl::HoverButton(CaptionButton button)
    {
        MinMaxCloseControl().HoverButton(button);
    }
    void TitlebarControl::PressButton(CaptionButton button)
    {
        MinMaxCloseControl().PressButton(button);
    }
    safe_void_coroutine TitlebarControl::ClickButton(CaptionButton button)
    {
        // GH#8587: Handle this on the _next_ pass of the UI thread. If we
        // handle this immediately, then we'll accidentally leave the button in
        // the "Hovered" state when we minimize. This will leave the button
        // visibly hovered in the taskbar preview for our window.
        auto weakThis{ get_weak() };
        co_await MinMaxCloseControl().Dispatcher();
        if (auto self{ weakThis.get() })
        {
            // Just handle this in the same way we would if the button were
            // clicked normally.
            switch (button)
            {
            case CaptionButton::Minimize:
                Minimize_Click(nullptr, nullptr);
                break;
            case CaptionButton::Maximize:
                Maximize_Click(nullptr, nullptr);
                break;
            case CaptionButton::Close:
                Close_Click(nullptr, nullptr);
                break;
            }
        }
    }
    void TitlebarControl::ReleaseButtons()
    {
        MinMaxCloseControl().ReleaseButtons();
    }

    void TitlebarControl::_backgroundChanged(winrt::Windows::UI::Xaml::Media::Brush brush)
    {
        // Loosely cribbed from TerminalPage::_SetNewTabButtonColor
        til::color c;
        if (auto acrylic = brush.try_as<winrt::Windows::UI::Xaml::Media::AcrylicBrush>())
        {
            c = acrylic.TintColor();
        }
        else if (auto solidColor = brush.try_as<winrt::Windows::UI::Xaml::Media::SolidColorBrush>())
        {
            c = solidColor.Color();
        }
        else
        {
            return;
        }

        constexpr auto lightnessThreshold = 0.6f;
        const auto isBrightColor = ColorFix::GetLightness(c) >= lightnessThreshold;
        MinMaxCloseControl().RequestedTheme(isBrightColor ? winrt::Windows::UI::Xaml::ElementTheme::Light :
                                                            winrt::Windows::UI::Xaml::ElementTheme::Dark);
    }

}
