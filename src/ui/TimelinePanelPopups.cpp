#include "ui/TimelinePanelPopups.h"

#include "ui/TimelinePanel.h"

namespace pvf {

TimelinePanel* TimelinePanel::openPopup(EntityId ownerId)
{
    if (!sessionMode() || ownerId == kInvalidEntity
        || ownerId == m_owner)
        return nullptr;
    if (m_popups.contains(ownerId))
    {
        ClipPopup* popup = m_popups.value(ownerId);
        popup->syncGeometry();
        popup->raise();
        return popup->panel();
    }
    const Entity* entity = entityById(ownerId);
    if (!entity)
        return nullptr;
    // Nesting is bounded by the model's acyclic parent chain, not by an
    // arbitrary depth cap; the viewport selection walk guards cycles itself.
    if (clipRectFor(ownerId).isEmpty())
    {
        ensureFrameVisible(clipStartOf(*entity));
    }
    auto* popup = sessionMode() && m_adapter
                      ? new ClipPopup(ownerId, this, m_adapter)
                      : nullptr;
    if (!popup)
        return nullptr;
    m_popups.insert(ownerId, popup);
    popup->panel()->setCurrentFrame(m_frame);
    popup->syncGeometry();
    return popup->panel();
}

void TimelinePanel::detachFromSource()
{
    // Runs from ~TimelinePanel while this panel's own members, m_popups
    // included, are still alive.  Clearing each popup's back-pointers first
    // means the deleteChildren() that ~QWidget() runs afterwards cannot lead a
    // popup back into a member that is already gone.
    //
    // Iterate over a copy: detachFromSource() calls removePopup(), which
    // erases from m_popups and would invalidate a live iterator.
    const auto popups = m_popups;
    m_popups.clear();
    for (ClipPopup* popup : popups)
    {
        if (popup)
            popup->detachFromSource();
    }
}

void TimelinePanel::closeAllPopups()
{
    const auto popups = m_popups;
    m_popups.clear();
    for (ClipPopup* popup : popups)
    {
        if (!popup)
            continue;
        // Disown before closing the nested panels: a nested popup may reach
        // its source panel further down this very list.
        popup->detachFromSource();
        if (popup->panel())
            popup->panel()->closeAllPopups();
        popup->hide();
        popup->deleteLater();
    }
}

void TimelinePanel::syncPopups()
{
    for (auto it = m_popups.begin(); it != m_popups.end(); ++it)
    {
        ClipPopup* popup = it.value();
        if (!popup)
            continue;
        if (!entityById(it.key()) || clipRectFor(it.key()).isEmpty())
        {
            popup->hide();
            continue;
        }
        popup->syncGeometry();
        if (popup->panel())
            popup->panel()->syncPopups();
    }
}

void TimelinePanel::removePopup(EntityId ownerId)
{
    m_popups.remove(ownerId);
}

void TimelinePanel::syncPopupGeometry()
{
    syncPopups();
}

} // namespace pvf