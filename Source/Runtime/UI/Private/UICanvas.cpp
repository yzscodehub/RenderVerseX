/**
 * @file UICanvas.cpp
 * @brief UICanvas implementation
 */

#include "UI/UICanvas.h"

#include "UI/UIContext.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace RVX::UI
{
namespace
{
    bool ContainsWidget(const Widget* root, const Widget* widget)
    {
        for (const Widget* current = widget; root && current; current = current->GetParent())
        {
            if (root == current)
            {
                return true;
            }
        }
        return false;
    }

    void CollectTabStops(const Widget* root, Widget* widget, std::vector<Widget*>& order)
    {
        if (!widget || widget->GetVisibility() != Visibility::Visible)
        {
            return;
        }

        const bool isRoot = widget == root;
        if (!isRoot && !widget->IsInteractive())
        {
            return;
        }

        if (!isRoot && widget->IsTabStop() && widget->GetWidth() > 0.0f &&
            widget->GetHeight() > 0.0f)
        {
            order.push_back(widget);
        }

        for (const Widget::Ptr& child : widget->GetChildren())
        {
            CollectTabStops(root, child.get(), order);
        }
    }

    Widget* FindSelfOrAncestorByName(Widget* widget, const Widget* root, const std::string& name)
    {
        for (Widget* current = widget; current; current = current->GetParent())
        {
            if (current->GetName() == name)
            {
                return current;
            }
            if (current == root)
            {
                break;
            }
        }
        return nullptr;
    }
}

void UICanvas::Initialize(float width, float height)
{
    m_width = width;
    m_height = height;

    auto root = std::make_shared<Widget>();
    root->SetName("Root");
    root->SetSize(width, height);
    SetRoot(std::move(root));
}

void UICanvas::Shutdown()
{
    SetRoot(nullptr);
}

void UICanvas::SetRoot(Widget::Ptr root)
{
    // Invalidate transitions already in progress on the old root.
    ++m_focusRevision;
    ++m_captureRevision;
    ++m_hoverRevision;
    m_focusScopeRoot.reset();
    m_focusedWidget.reset();
    m_hoveredWidget.reset();
    m_pressedWidget.reset();
    m_rebuiltPressedWidgetName.clear();
    m_root = std::move(root);
}

void UICanvas::SetSize(float width, float height)
{
    m_width = width;
    m_height = height;
    
    if (m_root)
    {
        m_root->SetSize(width, height);
        m_root->MarkLayoutDirty();
    }
}

void UICanvas::AddWidget(Widget::Ptr widget)
{
    if (m_root && widget)
    {
        m_root->AddChild(std::move(widget));
    }
}

void UICanvas::RemoveWidget(Widget::Ptr widget)
{
    const Widget::Ptr root = m_root;
    if (!root || !widget || widget->GetParent() != root.get())
    {
        return;
    }

    const auto focused = LockAttachedWidget(m_focusedWidget);
    const auto pressed = LockAttachedWidget(m_pressedWidget);
    const auto hovered = LockAttachedWidget(m_hoveredWidget);
    const auto scope = LockAttachedWidget(m_focusScopeRoot);
    if (ContainsWidget(widget.get(), scope.get()))
    {
        m_focusScopeRoot.reset();
    }
    if (ContainsWidget(widget.get(), hovered.get()))
    {
        m_hoveredWidget.reset();
    }
    if (ContainsWidget(widget.get(), pressed.get()))
    {
        // Editor rebuilds can explicitly replace a named direct child subtree
        // between press and release. A detached capture never creates a token.
        m_rebuiltPressedWidgetName = pressed->GetName();
        m_pressedWidget.reset();
    }

    root->RemoveChild(widget);
    if (ContainsWidget(widget.get(), focused.get()))
    {
        ClearFocus();
    }
}

Widget::Ptr UICanvas::FindWidget(const std::string& name) const
{
    if (!m_root) return nullptr;
    return m_root->FindChildRecursive(name);
}

Widget::Ptr UICanvas::LockAttachedWidget(const Widget::WeakPtr& widget) const
{
    auto target = widget.lock();
    return ContainsWidget(m_root.get(), target.get()) ? target : nullptr;
}

Widget* UICanvas::GetFocusedWidget() const
{
    auto focused = LockAttachedWidget(m_focusedWidget);
    return CanFocus(focused) ? focused.get() : nullptr;
}

Widget* UICanvas::GetFocusScopeRoot() const
{
    auto scope = LockAttachedWidget(m_focusScopeRoot);
    return scope && scope->IsVisible() ? scope.get() : nullptr;
}

bool UICanvas::CanFocus(const Widget::Ptr& widget) const
{
    const auto* scope = GetFocusScopeRoot();
    return widget && ContainsWidget(scope ? scope : m_root.get(), widget.get());
}

void UICanvas::SetFocusedWidget(Widget* widget)
{
    // A nested request from Blur or Focus takes precedence over this one.
    const uint64 revision = ++m_focusRevision;
    auto next = widget ? LockAttachedWidget(widget->weak_from_this()) : nullptr;
    if (!CanFocus(next))
    {
        next.reset();
    }

    const auto current = m_focusedWidget.lock();
    if (current == next)
    {
        return;
    }

    m_focusedWidget.reset();
    if (current)
    {
        current->Blur();
    }

    if (revision == m_focusRevision && CanFocus(next))
    {
        m_focusedWidget = next;
        next->Focus();
    }
}

void UICanvas::ClearFocus()
{
    SetFocusedWidget(nullptr);
}

void UICanvas::SetFocusScopeRoot(Widget* widget)
{
    m_focusScopeRoot = widget ? LockAttachedWidget(widget->weak_from_this()) : nullptr;
    const auto focused = m_focusedWidget.lock();
    if (focused && !CanFocus(focused))
    {
        ClearFocus();
    }
}

void UICanvas::ClearFocusScopeRoot()
{
    m_focusScopeRoot.reset();
}

Widget::Ptr UICanvas::ResolveFocusTraversalRoot() const
{
    auto scope = LockAttachedWidget(m_focusScopeRoot);
    return scope && scope->IsVisible() ? scope : m_root;
}

bool UICanvas::FocusNextWidget(bool reverse)
{
    const auto traversalRoot = ResolveFocusTraversalRoot();
    if (!traversalRoot)
    {
        return false;
    }

    std::vector<Widget*> tabStops;
    CollectTabStops(traversalRoot.get(), traversalRoot.get(), tabStops);
    if (tabStops.empty())
    {
        return false;
    }

    const auto focusedIt = std::find(tabStops.begin(), tabStops.end(), GetFocusedWidget());
    if (focusedIt == tabStops.end())
    {
        SetFocusedWidget(reverse ? tabStops.back() : tabStops.front());
        return true;
    }

    const size_t focusedIndex =
        static_cast<size_t>(std::distance(tabStops.begin(), focusedIt));
    const size_t nextIndex =
        reverse
            ? (focusedIndex == 0u ? tabStops.size() - 1u : focusedIndex - 1u)
            : ((focusedIndex + 1u) % tabStops.size());
    SetFocusedWidget(tabStops[nextIndex]);
    return true;
}

void UICanvas::Update(float deltaTime)
{
    (void)deltaTime;
    if (!m_enabled || !m_root) return;

    UpdateLayout();
}

void UICanvas::UpdateLayout()
{
    if (m_root && m_root->IsLayoutDirty())
    {
        m_root->Layout();
    }
}

void UICanvas::Render(UIRenderer& renderer)
{
    if (!m_enabled || !m_root) return;

    m_root->Render(renderer);
}

bool UICanvas::HandleEvent(const UIEvent& event)
{
    if (!m_enabled || !m_root) return false;

    // Transform position by scale factor
    UIEvent scaledEvent = event;
    scaledEvent.position /= m_scaleFactor;
    if (event.type == UIEventType::MouseMove || event.type == UIEventType::MouseDown ||
        event.type == UIEventType::MouseUp)
    {
        scaledEvent.targetOnly = true;
    }

    switch (event.type)
    {
        case UIEventType::MouseMove:
        {
            const uint64 revision = ++m_hoverRevision;
            const auto pressed = LockAttachedWidget(m_pressedWidget);
            if (pressed)
            {
                pressed->HandleEvent(scaledEvent);
            }
            else
            {
                m_pressedWidget.reset();
            }
            if (revision != m_hoverRevision)
            {
                return static_cast<bool>(pressed) || LockAttachedWidget(m_hoveredWidget);
            }

            const auto previous = LockAttachedWidget(m_hoveredWidget);
            auto hovered = HitTestAttached(scaledEvent.position);
            if (previous != hovered)
            {
                m_hoveredWidget.reset();
                if (previous)
                {
                    UIEvent leaveEvent;
                    leaveEvent.type = UIEventType::MouseLeave;
                    leaveEvent.targetOnly = true;
                    previous->HandleEvent(leaveEvent);
                    if (revision != m_hoverRevision)
                    {
                        return static_cast<bool>(pressed) || LockAttachedWidget(m_hoveredWidget);
                    }
                    // Leave can rebuild the tree or change hit testing.
                    hovered = HitTestAttached(scaledEvent.position);
                }

                m_hoveredWidget = hovered;
                if (hovered)
                {
                    UIEvent enterEvent;
                    enterEvent.type = UIEventType::MouseEnter;
                    enterEvent.targetOnly = true;
                    hovered->HandleEvent(enterEvent);
                }
            }
            else if (!previous)
            {
                m_hoveredWidget.reset();
            }

            return static_cast<bool>(pressed) || LockAttachedWidget(m_hoveredWidget);
        }

        case UIEventType::MouseDown:
        {
            ++m_hoverRevision;
            const uint64 revision = ++m_captureRevision;
            m_rebuiltPressedWidgetName.clear();
            m_pressedWidget.reset();
            const auto clicked = HitTestAttached(scaledEvent.position);
            SetFocusedWidget(clicked.get());

            // Focus callbacks may move the pointer without replacing this
            // press. Dispatch it only if no newer press or release replaced it.
            if (revision == m_captureRevision && ContainsWidget(m_root.get(), clicked.get()))
            {
                m_pressedWidget = clicked;
                return clicked->HandleEvent(scaledEvent);
            }
            return false;
        }

        case UIEventType::MouseUp:
        {
            ++m_hoverRevision;
            ++m_captureRevision;
            const auto pressed = LockAttachedWidget(m_pressedWidget);
            m_pressedWidget.reset();
            if (pressed)
            {
                // Consume this capture before dispatch so nested input can
                // begin another capture without the outer release clearing it.
                m_rebuiltPressedWidgetName.clear();
                pressed->HandleEvent(scaledEvent);
                return true;
            }
            return TryDispatchReleaseToRebuiltPressedWidget(scaledEvent);
        }

        case UIEventType::KeyDown:
        case UIEventType::KeyUp:
        case UIEventType::TextInput:
        {
            if (scaledEvent.type == UIEventType::KeyDown &&
                scaledEvent.keyCode == static_cast<int>(RVX_UI_KEY_TAB))
            {
                const bool reverse =
                    (scaledEvent.modifiers & ToMask(UIInputModifier::Shift)) != 0u;
                return FocusNextWidget(reverse);
            }

            const auto focused = LockAttachedWidget(m_focusedWidget);
            if (CanFocus(focused))
            {
                return focused->HandleEvent(scaledEvent);
            }
            return false;
        }

        default:
        {
            const auto root = m_root;
            return root->HandleEvent(scaledEvent);
        }
    }
}

Widget* UICanvas::HitTest(const Vec2& position) const
{
    const auto root = m_root;
    return root ? root->HitTest(position) : nullptr;
}

Widget::Ptr UICanvas::HitTestAttached(const Vec2& position) const
{
    const auto root = m_root;
    Widget* widget = root ? root->HitTest(position) : nullptr;
    if (!ContainsWidget(m_root.get(), widget))
    {
        return nullptr;
    }
    return widget->weak_from_this().lock();
}

bool UICanvas::TryDispatchReleaseToRebuiltPressedWidget(const UIEvent& event)
{
    if (m_rebuiltPressedWidgetName.empty())
    {
        return false;
    }

    const std::string name = std::exchange(m_rebuiltPressedWidgetName, {});
    const uint64 revision = m_captureRevision;
    const auto hovered = HitTestAttached(event.position);
    auto* matched = FindSelfOrAncestorByName(hovered.get(), m_root.get(), name);
    const auto released = matched ? matched->weak_from_this().lock() : nullptr;
    if (!released)
    {
        return false;
    }

    SetFocusedWidget(released.get());
    if (revision != m_captureRevision || !ContainsWidget(m_root.get(), released.get()))
    {
        return false;
    }

    UIEvent replayedPress = event;
    replayedPress.type = UIEventType::MouseDown;
    const bool pressHandled = released->HandleEvent(replayedPress);
    if (revision != m_captureRevision || !ContainsWidget(m_root.get(), released.get()))
    {
        return pressHandled;
    }
    const bool releaseHandled = released->HandleEvent(event);
    return pressHandled || releaseHandled;
}

} // namespace RVX::UI
