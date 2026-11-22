#include "ui/TimelinePanelPopups.h"

#include "ui/TimelinePanel.h"

#include <utility>

namespace pvf {

TimelinePanel* TimelinePanel::openPopup(EntityId ownerId)
{
    if (!sessionMode() || ownerId == kInvalidEntity
        || ownerId == m_owner)
        return nullptr;
    if (QPointer<ClipPopup> popup = m_popups.value(ownerId))
    {
        popup->syncGeometry();
        popup->raise();
        return popup->panel();
    }
    // A null entry only means the popup was destroyed; fall through and
    // reopen it instead of leaving a dead key behind.
    m_popups.remove(ownerId);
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

void TimelinePanel::closeAllPopups()
{
    // Capture first: closing a child can delete a sibling entry from the map
    // (a QPointer there turns null as soon as the widget is destroyed).
    QVector<QPointer<ClipPopup>> popups;
    popups.reserve(m_popups.size());
    for (const QPointer<ClipPopup>& popup : std::as_const(m_popups))
        popups.append(popup);
    m_popups.clear();
    for (const QPointer<ClipPopup>& popup : popups)
    {
        if (!popup)
            continue;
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
        if (ClipPopup* popup = it.value())
        {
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
