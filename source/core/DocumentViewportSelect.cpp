// DocumentViewport members kept out of DocumentViewport.cpp: a finger tap
// selects a line or a shape (whatever the tool), and the box the selection
// menu sits next to.

#include <functional>
#include "DocumentViewport.h"
#include "DrawingSettings.h"
#include "../compat/qt_compat.h"
#include "../layers/VectorLayer.h"

#include <QTouchEvent>
#include <QTransform>

namespace {

/// What a finger tap may select: straight lines, arrows and cleaned closed
/// shapes. Handwriting never: a resting finger must not grab a word.
bool tapSelectable(const VectorStroke& s)
{
    if (s.isStraightLine() || s.arrowStart != StrokeStyle::None || s.arrowEnd != StrokeStyle::None) {
        return true;
    }
    // A cleaned shape is closed exactly and has one width all along.
    if (s.points.size() < 4 || QLineF(s.points.first().pos, s.points.last().pos).length() > 0.5) {
        return false;
    }
    for (const StrokePoint& pt : s.points) {
        if (pt.pressure != s.points.first().pressure) {
            return false;
        }
    }
    return true;
}

} // namespace

bool DocumentViewport::fingerTapEnded(QTouchEvent* event)
{
    const auto points = SN_TOUCH_POINTS(event);
    const DrawingSettings& settings = DrawingSettings::get();
    switch (event->type()) {
    case QEvent::TouchBegin:
        m_fingerTap = settings.fingerTapSelects && points.size() == 1 && m_document;
        if (m_fingerTap) {
            m_fingerTapPos = SN_TP_POS(points.first());
            m_fingerTapClock.start();
        }
        return false;
    case QEvent::TouchUpdate:
        if (m_fingerTap && (points.size() != 1
                            || QLineF(SN_TP_POS(points.first()), m_fingerTapPos).length() > settings.tapSlopPx)) {
            m_fingerTap = false;   // A drag or a second finger: the page pans or zooms
        }
        return false;
    case QEvent::TouchEnd: {
        const bool tap = m_fingerTap && m_fingerTapClock.elapsed() <= settings.tapMs;
        m_fingerTap = false;
        return tap;
    }
    default:
        m_fingerTap = false;
        return false;
    }
}

void DocumentViewport::selectByFingerTap(const QPointF& viewportPos)
{
    if (!m_document || m_pointerActive) {
        return;   // The pen is busy
    }
    const ToolType back = m_fingerTapSwitched ? m_toolBeforeFingerTap : m_currentTool;
    // Let go of the selection first (a moved one is written back), so the tap
    // sees the page as it is now.
    if (m_lassoSelection.isValid()) {
        if (m_lassoSelection.hasTransform()) {
            applySelectionTransform();
        } else {
            clearLassoSelection();
        }
    }
    if (!m_selectedObjects.isEmpty()) {
        deselectAllObjects();
    }

    InsertedObject* hit = objectAtPoint(viewportToDocument(viewportPos));
    if (hit && (hit->type() == QLatin1String("shape") || hit->type() == QLatin1String("connector"))) {
        switchForFingerTap(ToolType::Shape, back);
        selectObject(hit, false);
        update();
        return;
    }
    // A finger tap on a picture selects it, in any tool; then a finger moves it.
    // Not a picture fixed to the page: it is background, the picture tool frees it.
    if (hit && hit->type() == QLatin1String("image") && !hit->locked) {
        switchForFingerTap(ToolType::ObjectSelect, back);
        setObjectActionMode(ObjectActionMode::Select);
        selectObject(hit, false);
        update();
        return;
    }
    if (selectStrokeByTap(viewportPos, back)) {
        return;
    }
    if (m_fingerTapSwitched) {
        returnFromFingerTap();   // Empty paper
    }
    update();
}

bool DocumentViewport::selectStrokeByTap(const QPointF& viewportPos, ToolType back)
{
    const qreal reach = DrawingSettings::get().tapReachPx / qMax(m_zoomLevel, 0.01);
    const auto pick = [reach](const QVector<VectorStroke>& strokes, const QPointF& local) {
        for (int i = static_cast<int>(strokes.size()) - 1; i >= 0; --i) {   // The line on top first
            if (tapSelectable(strokes[i]) && strokes[i].containsPoint(local, reach)) {
                return i;
            }
        }
        return -1;
    };
    // Same selection as a lasso around that one line (finalizeLassoSelection).
    const auto select = [this](const VectorStroke& stroke, int index) {
        m_lassoSelection.selectedStrokes.append(stroke);
        m_lassoSelection.originalIndices.append(index);
        m_lassoSelection.boundingBox = calculateSelectionBoundingBox();
        m_lassoSelection.transformOrigin = m_lassoSelection.boundingBox.center();
        invalidateSelectionCache();
        m_selectionBackgroundSnapshot = QPixmap();
        emit lassoSelectionChanged(true);
        update();
    };

    if (m_document->isEdgeless()) {
        const QPointF doc = viewportToDocument(viewportPos);
        const qreal m = reach + EDGELESS_STROKE_MARGIN;
        for (const auto& coord : m_document->tilesInRect(QRectF(doc.x() - m, doc.y() - m, 2 * m, 2 * m))) {
            Page* tile = m_document->getTile(coord.first, coord.second);
            if (!tile || m_edgelessActiveLayerIndex >= tile->layerCount()) continue;
            VectorLayer* layer = tile->layer(m_edgelessActiveLayerIndex);
            if (!layer) continue;
            const QPointF origin(coord.first * Document::EDGELESS_TILE_SIZE,
                                 coord.second * Document::EDGELESS_TILE_SIZE);
            const int index = pick(layer->strokes(), doc - origin);
            if (index < 0) continue;
            VectorStroke stroke = layer->strokes()[index];   // Document coordinates while selected
            for (StrokePoint& pt : stroke.points) {
                pt.pos += origin;
            }
            stroke.updateBoundingBox();
            switchForFingerTap(ToolType::Lasso, back);
            m_lassoSelection.clear();
            m_lassoSelection.sourceLayerIndex = m_edgelessActiveLayerIndex;
            m_lassoSelection.sourceTileCoord = coord;
            select(stroke, index);
            return true;
        }
        return false;
    }

    const PageHit hit = viewportToPage(viewportPos);
    Page* page = hit.valid() ? m_document->page(hit.pageIndex) : nullptr;
    VectorLayer* layer = page ? page->activeLayer() : nullptr;
    const int index = layer ? pick(layer->strokes(), hit.pagePoint) : -1;
    if (index < 0) {
        return false;
    }
    switchForFingerTap(ToolType::Lasso, back);
    m_lassoSelection.clear();
    m_lassoSelection.sourcePageIndex = hit.pageIndex;
    m_lassoSelection.sourceLayerIndex = page->activeLayerIndex;
    select(layer->strokes()[index], index);
    return true;
}

void DocumentViewport::switchForFingerTap(ToolType tool, ToolType back)
{
    const bool straight = m_fingerTapSwitched ? m_straightBeforeFingerTap : m_straightLineMode;
    setCurrentTool(tool);   // Clears m_fingerTapSwitched when the tool changes
    m_toolBeforeFingerTap = back;
    m_straightBeforeFingerTap = straight;
    m_fingerTapSwitched = tool != back;
}

void DocumentViewport::returnFromFingerTap()
{
    const bool straight = m_straightBeforeFingerTap;
    setCurrentTool(m_toolBeforeFingerTap);   // Also lets go of the selection
    if (straight) {
        setStraightLineMode(true);   // The lasso turned it off
    }
}

bool DocumentViewport::pressOnSelection(const QPointF& viewportPos) const
{
    if (m_lassoSelection.isValid() && hitTestSelectionHandles(viewportPos) != HandleHit::None) {
        return true;
    }
    return !m_selectedObjects.isEmpty()
           && (objectHandleAtPoint(viewportPos) != HandleHit::None
               || m_selectedObjects.contains(objectAtPoint(viewportToDocument(viewportPos))));
}

QRect DocumentViewport::selectionMenuAnchor() const
{
    if (!m_document) {
        return QRect();
    }
    QPolygonF pts;   // Viewport points the menu must leave uncovered: the box and its handles
    if (m_lassoSelection.isValid()) {
        QPointF a, b;
        if (lassoLineEnds(&a, &b)) {
            pts << selectionToViewport(a) << selectionToViewport(b);
        } else {
            const QTransform t = buildSelectionTransform();
            for (const QPointF& p : getHandlePositions()) {
                pts << selectionToViewport(t.map(p));
            }
        }
    }
    for (InsertedObject* obj : m_selectedObjects) {
        QPointF a, b;
        if (connectorEnds(obj, &a, &b)) {
            pts << a << b;
            continue;
        }
        const QRectF box = objectBoundsInViewport(obj);
        if (box.isEmpty()) continue;
        QTransform turn;   // The handles turn with the object, the rotate handle above its top
        turn.translate(box.center().x(), box.center().y());
        turn.rotate(obj->rotation);
        turn.translate(-box.center().x(), -box.center().y());
        pts << turn.map(box.topLeft()) << turn.map(box.topRight())
            << turn.map(box.bottomLeft()) << turn.map(box.bottomRight())
            << turn.map(QPointF(box.center().x(), box.top() - ROTATE_HANDLE_OFFSET));
    }
    if (pts.isEmpty()) {
        return QRect();
    }
    const qreal pad = HANDLE_HIT_SIZE / 2.0;
    const QRectF r = pts.boundingRect().adjusted(-pad, -pad, pad, pad);
    // During a pan or pinch the page is a moved picture: follow it.
    return QRectF(gestureMap(r.topLeft()), gestureMap(r.bottomRight())).toAlignedRect();
}

void DocumentViewport::trackSelectionMenuAnchor()
{
    if (m_menuAnchor.isNull() && !m_lassoSelection.isValid() && m_selectedObjects.isEmpty()) {
        return;
    }
    const QRect anchor = selectionMenuAnchor();
    if (anchor != m_menuAnchor) {
        m_menuAnchor = anchor;
        emit selectionMenuAnchorChanged();
    }
}

// ---------------------------------------------------------------------------
// Add or remove space. The lines under the press become a lasso selection,
// so the drag is as smooth as a lasso move (one cached picture), and the
// lift is the lasso's own commit and undo step.
// ---------------------------------------------------------------------------

void DocumentViewport::armSpaceTool()
{
    m_spaceArmed = true;
    m_spaceGuideY = -1;
    setMouseTracking(true);   // the guide line follows the mouse without a button
    setCursor(Qt::SizeVerCursor);
}

bool DocumentViewport::spacePress(const PointerEvent& pe)
{
    if (!m_spaceArmed) return false;
    m_spaceArmed = false;
    if (m_lassoSelection.isValid()) {   // let go of what was selected
        if (m_lassoSelection.hasTransform()) applySelectionTransform();
        else clearLassoSelection();
    }
    QRectF below;
    m_spacePage = -1;
    m_spacePressY = pe.viewportPos.y();
    spaceGuideTo(m_spacePressY);
    if (m_document->isEdgeless()) {
        // shortcut: only the columns in view move, down to the last tile that
        // exists; take every column if users ask.
        const QPointF at = viewportToDocument(pe.viewportPos);
        const QPointF left = viewportToDocument(QPointF(0, 0));
        const QPointF right = viewportToDocument(QPointF(width(), height()));
        qreal bottom = right.y();
        for (const Document::TileCoord& coord : m_document->allTileCoords()) {
            bottom = qMax(bottom, (coord.second + 1) * qreal(Document::EDGELESS_TILE_SIZE));
        }
        below = QRectF(left.x(), at.y(), right.x() - left.x(), bottom - at.y());
    } else if (pe.pageHit.valid() && m_document->page(pe.pageHit.pageIndex)) {
        const QSizeF size = m_document->page(pe.pageHit.pageIndex)->size;
        m_lassoSelection.sourcePageIndex = pe.pageHit.pageIndex;
        m_spacePage = pe.pageHit.pageIndex;
        m_spaceLayer = m_document->page(m_spacePage)->activeLayerIndex;
        // Wider and taller than the page: lines that hang over its edge count too.
        below = QRectF(-size.width(), pe.pageHit.pagePoint.y(), 3 * size.width(), 2 * size.height());
    }
    m_spaceBelow = below;
    if (below.isValid()) {
        m_lassoPath = QPolygonF(below);
        const QSignalBlocker quiet(this);   // no selection menu for this selection
        finalizeLassoSelection();
    }
    if (m_lassoSelection.isValid()) {
        startSelectionTransform(HandleHit::Inside, pe.viewportPos);
    }
    m_spaceDrag = below.isValid();   // also with pictures only under the press
    if (!m_spaceDrag) {
        updateHighlighterCursor();   // nothing under the press: the tool's cursor is back
    }
    return true;
}

bool DocumentViewport::spaceMove(const PointerEvent& pe)
{
    if (!m_spaceDrag) return false;
    spaceGuideTo(pe.viewportPos.y());
    if (m_isTransformingSelection) {
        updateSelectionTransform(QPointF(m_transformStartPos.x(), pe.viewportPos.y()));   // up and down only
    }
    return true;
}

bool DocumentViewport::spaceRelease(const PointerEvent& pe)
{
    if (!m_spaceDrag) return false;
    if (m_isTransformingSelection) finalizeSelectionTransform();
    m_spaceDrag = false;
    m_undoGroup = ++m_lastUndoGroup;   // the lines and the pictures: one undo step
    m_spaceCommit = true;
    if (m_lassoSelection.hasTransform()) applySelectionTransform();   // commits and lets go
    else if (m_lassoSelection.isValid()) clearLassoSelection();
    m_spaceCommit = false;
    m_spaceGuideY = -1;

    // Pictures, text boxes and shapes that start under the press move too.
    // shortcut: they jump when the pen lifts (the lines move live); move them
    // in the lasso's picture if users ask.
    const qreal dy = (pe.viewportPos.y() - m_spacePressY) / m_zoomLevel;
    const bool edgeless = m_document->isEdgeless();
    const auto origin = [](Document::TileCoord t) {
        return QPointF(t.first, t.second) * qreal(Document::EDGELESS_TILE_SIZE);
    };
    struct Under { InsertedObject* obj; Document::TileCoord tile; };
    QVector<Under> under;
    if (!qFuzzyIsNull(dy) && edgeless) {
        for (const Document::TileCoord& coord : m_document->allLoadedTileCoords()) {
            Page* tile = m_document->getTile(coord.first, coord.second);
            for (int i = 0; tile && i < static_cast<int>(tile->objects.size()); ++i) {
                InsertedObject* obj = tile->objects[i].get();
                if (obj && !obj->locked && m_spaceBelow.contains(origin(coord) + obj->position)) under.append({obj, coord});
            }
        }
    } else if (Page* page = !qFuzzyIsNull(dy) && m_spacePage >= 0 ? m_document->page(m_spacePage) : nullptr) {
        for (const auto& owned : page->objects) {
            if (owned && !owned->locked && owned->position.y() >= m_spaceBelow.top()) under.append({owned.get(), {0, 0}});
        }
    }
    for (const Under& item : under) {
        const QPointF old = item.obj->position;
        Document::TileCoord to = item.tile;
        if (edgeless) {
            // A picture lives in the tile of its top left corner (as after a drag).
            const QPointF doc = origin(item.tile) + old + QPointF(0, dy);
            to = m_document->tileCoordForPoint(doc);
            if (to != item.tile) {
                Page* from = m_document->getTile(item.tile.first, item.tile.second);
                Page* dest = m_document->getOrCreateTile(to.first, to.second);
                std::unique_ptr<InsertedObject> taken = from && dest ? from->extractObject(item.obj->id) : nullptr;
                if (!taken) continue;
                taken->position = doc - origin(to);
                dest->addObject(std::move(taken));
            } else {
                item.obj->position = doc - origin(to);
            }
            m_document->markTileDirty(item.tile);
            m_document->markTileDirty(to);
        } else {
            item.obj->position.ry() += dy;
        }
        pushObjectMoveUndo(item.obj, old, m_spacePage, item.tile, to);
    }
    if (!edgeless && m_spacePage >= 0 && !qFuzzyIsNull(dy)) spaceSettlePages(m_spacePage, dy);
    m_undoGroup = 0;
    if (!under.isEmpty()) {
        if (!edgeless) {
            m_document->markPageDirty(m_spacePage);
            emit pageModified(m_spacePage);
        }
        emit documentModified();
    }
    m_pointerActive = false;
    m_activeSource = PointerEvent::Unknown;
    m_activeDrawingPage = -1;
    updateHighlighterCursor();
    update();
    return true;
}

void DocumentViewport::pushPagesInsertedUndo(int first, int count, bool replaceImportStep)
{
    if (!m_document || count <= 0) return;
    if (replaceImportStep && !m_undoStack.isEmpty() && m_undoStack.top().type == UndoAction::PageInsert) {
        m_undoStack.pop();
    }
    UndoAction action;
    action.type = UndoAction::PageInsert;
    for (int i = first; i < first + count; ++i) {
        const Page* page = m_document->page(i);
        if (!page) continue;
        UndoAction::DeletedPageSnapshot snap;
        snap.index = i;
        snap.pageJson = page->toJson();
        action.deletedPages.append(snap);
    }
    action.focusPageIndex = qBound(0, first, m_document->pageCount() - 1);
    pushUndoAction(action);
}

void DocumentViewport::spaceGuideTo(qreal viewportY)
{
    if (qFuzzyCompare(viewportY + 1.0, m_spaceGuideY + 1.0)) return;
    // Only the two thin bands of the old and the new line are painted again.
    for (qreal y : {m_spaceGuideY, viewportY}) {
        if (y >= 0) update(QRect(0, qRound(y) - 3, width(), 6));
    }
    m_spaceGuideY = viewportY;
}

void DocumentViewport::renderSpaceGuide(QPainter& painter)
{
    if ((!m_spaceArmed && !m_spaceDrag) || m_spaceGuideY < 0 || m_grabbingFrame) return;
    // What is under this line moves. 70 % opaque: the ink under it stays readable.
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, false);
    painter.setPen(QPen(QColor(0, 120, 215, 178), 2));
    painter.drawLine(QPointF(0, m_spaceGuideY), QPointF(width(), m_spaceGuideY));
    painter.restore();
}

// ---------------------------------------------------------------------------
// The space tool and the bottom of a page. What is pushed past the bottom goes
// to a page made for it, right after; pulled back up, it returns, and the
// page is removed once empty. Such pages form a chain: a move shifts them too.
// ---------------------------------------------------------------------------

bool DocumentViewport::spaceIsOverflowPage(int pageIndex) const
{
    return pageIndex >= 0 && pageIndex < m_document->pageCount()
           && m_spaceOverflowPages.contains(m_document->pageUuidAt(pageIndex));
}

bool DocumentViewport::spaceHasItems(int pageIndex, const std::function<bool(qreal)>& pick) const
{
    Page* page = m_document->page(pageIndex);
    if (!page) return false;
    if (const VectorLayer* layer = page->layer(m_spaceLayer)) {
        for (const VectorStroke& stroke : layer->strokes()) {
            if (pick(stroke.boundingBox.center().y())) return true;
        }
    }
    for (const auto& obj : page->objects) {
        if (obj && !obj->locked && pick(obj->position.y() + obj->size.height() / 2)) return true;
    }
    return false;
}

void DocumentViewport::spaceMoveItems(int from, int to, const std::function<bool(qreal)>& pick, qreal shiftY)
{
    Page* src = m_document->page(from);
    Page* dst = m_document->page(to);
    if (!src || !dst) return;

    // Lines: the same undo entry as a lasso move (removed here, added there).
    UndoAction action;
    action.type = UndoAction::TransformSelection;
    action.layerIndex = m_spaceLayer;
    QVector<VectorStroke> taken;
    if (VectorLayer* layer = src->layer(m_spaceLayer)) {
        QVector<VectorStroke>& all = layer->strokes();
        for (int i = static_cast<int>(all.size()) - 1; i >= 0; --i) {
            if (!pick(all[i].boundingBox.center().y())) continue;
            UndoAction::StrokeSegment seg;
            seg.pageIndex = from;
            seg.stroke = all[i];
            action.removedSegments.append(seg);
            taken.prepend(all[i]);
            all.removeAt(i);
        }
        if (!taken.isEmpty()) layer->invalidateStrokeCache();
    }
    if (!taken.isEmpty()) {
        while (dst->layerCount() <= m_spaceLayer) dst->addLayer(QString("Layer %1").arg(dst->layerCount() + 1));
        VectorLayer* dstLayer = dst->layer(m_spaceLayer);
        for (VectorStroke stroke : taken) {
            for (StrokePoint& pt : stroke.points) pt.pos.ry() += shiftY;
            stroke.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            stroke.updateBoundingBox();
            dstLayer->addStroke(stroke);
            UndoAction::StrokeSegment seg;
            seg.pageIndex = to;
            seg.stroke = stroke;
            action.addedSegments.append(seg);
        }
        dstLayer->invalidateStrokeCache();
        pushUndoAction(action);
    }

    // Objects (pictures, text boxes, shapes), not the fixed ones.
    QVector<InsertedObject*> objects;
    for (const auto& obj : src->objects) {
        if (obj && !obj->locked && pick(obj->position.y() + obj->size.height() / 2)) objects.append(obj.get());
    }
    for (InsertedObject* obj : objects) {
        const QPointF old = obj->position;
        if (from == to) {
            obj->position.ry() += shiftY;
            pushObjectMoveUndo(obj, old, from);
            continue;
        }
        std::unique_ptr<InsertedObject> moved = src->extractObject(obj->id);
        if (!moved) continue;
        moved->position.ry() += shiftY;
        dst->addObject(std::move(moved));   // the object itself does not move in memory
        pushObjectMoveUndo(obj, old, to, {0, 0}, {0, 0}, from, to);
    }
    if (!taken.isEmpty() || !objects.isEmpty()) {
        m_document->markPageDirty(from);
        m_document->markPageDirty(to);
        m_ocrDirtyPages.insert(from);
        m_ocrDirtyPages.insert(to);
        emit pageModified(from);
        if (to != from) emit pageModified(to);
    }
}

void DocumentViewport::spaceSettlePages(int pageIndex, qreal dy)
{
    bool structure = false;
    // A press on a page the tool made: what goes above its top returns to the
    // page before, so the pass starts there.
    const int start = spaceIsOverflowPage(pageIndex) ? pageIndex - 1 : pageIndex;
    int last = start;   // the last page of the chain
    for (int i = start;; ++i) {
        last = i;
        Page* page = m_document->page(i);
        if (!page) break;
        const qreal height = page->size.height();
        bool hasNext = spaceIsOverflowPage(i + 1);
        // The page made for this one is the same sheet going on: it moves too.
        // (Not the pressed page: the gesture itself moved what is on it.)
        if (hasNext && i + 1 > pageIndex) spaceMoveItems(i + 1, i + 1, [](qreal) { return true; }, dy);
        const auto below = [height](qreal y) { return y > height; };
        if (spaceHasItems(i, below)) {
            if (!hasNext) {
                Page* made = m_document->insertPage(i + 1);
                if (!made) break;
                page = m_document->page(i);
                made->size = page->size;
                m_document->setPageSize(i + 1, page->size);
                if (page->backgroundType != Page::BackgroundType::PDF) {   // the same paper goes on
                    made->backgroundType = page->backgroundType;
                    made->paperId = page->paperId;
                    made->backgroundColor = page->backgroundColor;
                    made->gridColor = page->gridColor;
                    made->gridSpacing = page->gridSpacing;
                    made->lineSpacing = page->lineSpacing;
                    if (!page->customImage.isEmpty()) {
                        made->customImage = page->customImage;
                        made->loadCustomBackground(m_document->bundlePath());
                    }
                }
                m_spaceOverflowPages.insert(made->uuid);
                pushPagesInsertedUndo(i + 1, 1);   // while it is empty: undo removes it after its lines went back
                hasNext = structure = true;
            }
            spaceMoveItems(i, i + 1, below, -height);
        }
        if (!hasNext) break;
        spaceMoveItems(i + 1, i, [](qreal y) { return y < 0; }, height);
    }
    // An empty page that the tool made is removed, the last one first.
    for (int i = last; i > start; --i) {
        Page* page = m_document->page(i);
        if (!page || !spaceIsOverflowPage(i) || !page->objects.empty()) continue;
        bool empty = true;
        for (int l = 0; l < page->layerCount() && empty; ++l) {
            if (page->layer(l) && !page->layer(l)->isEmpty()) empty = false;
        }
        if (!empty) continue;
        UndoAction action;
        action.type = UndoAction::PageDelete;
        UndoAction::DeletedPageSnapshot snap;
        snap.index = i;
        snap.pageJson = page->toJson();
        if (!m_document->removePage(i)) continue;
        // The view must not point at the page that is gone (it can be the pressed one).
        if (m_currentPageIndex == i) m_currentPageIndex = start;
        else if (m_currentPageIndex > i) --m_currentPageIndex;
        if (m_spacePage == i) m_spacePage = start;
        else if (m_spacePage > i) --m_spacePage;
        action.deletedPages.append(snap);
        action.focusPageIndex = start;
        pushUndoAction(action);
        structure = true;
    }
    if (structure) {
        notifyDocumentStructureChanged();
        emit currentPageChanged(m_currentPageIndex);
        emit pagesChangedBySpaceTool();
    }
    update();
}
