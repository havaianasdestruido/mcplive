/*
    SPDX-FileCopyrightText: 2008 Marco Gittler <g.marco@freenet.de>
    SPDX-FileCopyrightText: 2008 Jean-Baptiste Mardelle <jb@kdenlive.org>

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "richtextshadow.h"

#include <QFont>
#include <QGraphicsEffect>
#include <QPointer>
#include <QGraphicsScene>
#include <QGraphicsSvgItem>
#include <QGraphicsTextItem>
#include <QPen>
#include <QTextOption>

class MyQGraphicsEffect : public QGraphicsEffect
{
public:
    explicit MyQGraphicsEffect(QObject *parent = nullptr);
    void setOffset(int xOffset, int yOffset, int blur);
    void setShadow(const QImage &image, const QPointF &origin = QPointF());

protected:
    void draw(QPainter *painter) override;
    QRectF boundingRectFor(const QRectF &sourceRect) const override;

private:
    int m_xOffset{0};
    int m_yOffset{0};
    int m_blur{0};
    QImage m_shadow;
    QPointF m_shadowOrigin;
};

class MyTextItem : public QGraphicsTextItem
{
    Q_OBJECT
public:
    MyTextItem(const QString &txt, QGraphicsItem *parent = nullptr);
    void setAlignment(Qt::Alignment alignment);
    /** @brief returns an extended bounding containing shadow */
    QRectF boundingRect() const override;
    /** @brief returns the normal bounding rect around text */
    QRectF baseBoundingRect() const;
    Qt::Alignment alignment() const;
    void updateShadow(bool enabled, int blur, int xoffset, int yoffset, QColor color);
    QStringList shadowInfo() const;
    TitlerShadowV1::Style defaultShadow() const;
    void applyShadowProperty(int property, const QVariant &value);
    void loadShadow(const QStringList &info);
    void updateTW(bool enabled, int step, int mode, int sigma, int seed);
    QStringList twInfo() const;
    void loadTW(const QStringList &info);
    void mouseDoubleClickEvent(QGraphicsSceneMouseEvent *evt) override;
    void setTextColor(const QColor &col);
    void setOutline(qreal width, const QColor &color);
    void applyOutlineWidth(qreal width);
    void applyOutlineColor(const QColor &color);
    QPen defaultOutline() const;

Q_SIGNALS:
    // Rich text: caret/selection formatting changed.
    void cursorFormatChanged(MyTextItem *item);

protected:
    QVariant itemChange(GraphicsItemChange change, const QVariant &value) override;
    void paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *w) override;
    bool sceneEvent(QEvent *event) override;
    void mousePressEvent(QGraphicsSceneMouseEvent *event) override;
    void mouseReleaseEvent(QGraphicsSceneMouseEvent *event) override;

private:
    bool m_richTextLayoutBusy{false}; // Rich text layout recursion guard
    Qt::Alignment m_alignment;
    bool m_shadowEnabled{false};
    TitlerShadowV1::Layers m_selectiveShadows;
    QPoint m_shadowOffset;
    int m_shadowBlur{0};
    QColor m_shadowColor;
    QPen m_outlinePen{Qt::NoPen};
    qreal m_outlineMargin{0};
    QRectF m_inkBounds;
    // QPointer: setGraphicsEffect() takes ownership and deletes the
    // previous effect, so an external replacement (e.g. a title XML
    // <effect type="blur"> node applied in loadItemFromXml) destroys
    // this object behind our back. A raw pointer dangled and the next
    // boundingRect()/updateShadow() dereferenced freed memory.
    QPointer<MyQGraphicsEffect> m_shadowEffect;
    // Cached outline strokes (document coordinates), rebuilt only when the
    // document or layout inputs below change. Repaints of an unchanged item
    // (caret blink, drag, selection, zoom) replay them instead of rebuilding
    // a QPainterPath per glyph. Invalidated on contentsChanged via
    // doUpdateGeometry(); the key also covers layout-only changes that do
    // not bump QTextDocument::revision() (text width, default font).
    QVector<TitlerOutline::Stroke> m_outlineStrokes;
    bool m_outlineStrokesValid{false};
    int m_outlineCacheRevision{-1};
    QPen m_outlineCachePen{Qt::NoPen};
    qreal m_outlineCacheTextWidth{-1};
    qreal m_outlineCacheMargin{-1};
    qreal m_outlineCacheIndentWidth{-1};
    QFont m_outlineCacheFont;
    QFont m_outlineCacheDefaultFont;
    QTextOption m_outlineCacheTextOption;
    // Shadow render cache key, same idea as the outline cache above: the
    // shadow image/layers are a pure function of these inputs, and a single
    // edit reaches updateShadow() twice (contentsChanged -> doUpdateGeometry,
    // plus the explicit doUpdateGeometry() in applyShadowProperty/setOutline),
    // each time redrawing, tinting and blurring a full-size image.
    bool m_shadowCacheValid{false};
    int m_shadowCacheRevision{-1};
    QPen m_shadowCachePen{Qt::NoPen};
    qreal m_shadowCacheTextWidth{-1};
    qreal m_shadowCacheMargin{-1};
    qreal m_shadowCacheIndentWidth{-1};
    QFont m_shadowCacheFont;
    QFont m_shadowCacheDefaultFont;
    QTextOption m_shadowCacheTextOption;
    QSizeF m_shadowCachePageSize;
    QRectF m_shadowCacheBaseRect;
    QRectF m_shadowCacheInkBounds;
    qreal m_shadowCacheOutlineMargin{-1};
    bool m_shadowCacheEnabled{false};
    int m_shadowCacheBlur{0};
    QPoint m_shadowCacheOffset;
    QColor m_shadowCacheColor;
    QColor m_shadowCacheTextColor;
    QString m_shadowCacheGradient;
    const QVector<TitlerOutline::Stroke> &outlineStrokes();
    void updateShadow();
    void blurShadow(QImage &image, int radius);
    void refreshFormat();
    bool m_tw_enabled;
    int m_tw_step;
    int m_tw_mode;
    int m_tw_sigma;
    int m_tw_seed;

public Q_SLOTS:
    void doUpdateGeometry();
    void updateGeometry();
};

class MyRectItem : public QGraphicsRectItem
{
public:
    explicit MyRectItem(QGraphicsItem *parent = nullptr);
    void setRect(const QRectF &rectangle);
    void setCornerRadius(int cornerRadius);
    int cornerRadius() const;
    int normalizedCornerRadius() const;

protected:
    QVariant itemChange(GraphicsItemChange change, const QVariant &value) override;
    void paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *widget = nullptr) override;

private:
    QRectF m_rect;
    int m_cornerRadius;
};

class MyEllipseItem : public QGraphicsEllipseItem
{
public:
    explicit MyEllipseItem(QGraphicsItem *parent = nullptr);
    void setRect(const QRectF &rectangle);

protected:
    QVariant itemChange(GraphicsItemChange change, const QVariant &value) override;

private:
    QRectF m_ellipse;
};

class MyPixmapItem : public QGraphicsPixmapItem
{
public:
    MyPixmapItem(const QPixmap &pixmap, QGraphicsItem *parent = nullptr);

protected:
    QVariant itemChange(GraphicsItemChange change, const QVariant &value) override;
};

class MySvgItem : public QGraphicsSvgItem
{
public:
    MySvgItem(const QString &fileName = QString(), QGraphicsItem *parent = nullptr);

protected:
    QVariant itemChange(GraphicsItemChange change, const QVariant &value) override;
};

class GraphicsSceneRectMove : public QGraphicsScene
{
    Q_OBJECT
public:
    explicit GraphicsSceneRectMove(int titlerVersion, int frameWidth, int frameHeight, QObject *parent = nullptr);
    enum resizeModes { NoResize = 0, TopLeft, BottomLeft, TopRight, BottomRight, Left, Right, Up, Down, RadiusAdjust };
    enum TITLETOOL { TITLE_SELECT = 0, TITLE_RECTANGLE = 1, TITLE_TEXT = 2, TITLE_IMAGE = 3, TITLE_ELLIPSE = 4 };
    void setSelectedItem(QGraphicsItem *item);
    void setScale(double s);
    void setZoom(double s);
    void setTool(TITLETOOL tool);
    TITLETOOL tool() const;
    /** @brief Get out of text edit mode. If reset is true, we also unselect all items */
    void clearTextSelection(bool reset = true);
    int gridSize() const;
    void addNewItem(QGraphicsItem *item);
    /** @brief Get current resize mode */
    GraphicsSceneRectMove::resizeModes resizeMode() const;

public Q_SLOTS:
    void slotUpdateFontSize(int s);
    void slotUseGrid(bool enableGrid);

protected:
    void keyPressEvent(QKeyEvent *keyEvent) override;
    void mousePressEvent(QGraphicsSceneMouseEvent *) override;
    void mouseReleaseEvent(QGraphicsSceneMouseEvent *) override;
    void mouseDoubleClickEvent(QGraphicsSceneMouseEvent *e) override;
    /** @brief Resizes and moves items */
    void mouseMoveEvent(QGraphicsSceneMouseEvent *) override;
    void wheelEvent(QGraphicsSceneWheelEvent *wheelEvent) override;
    void drawForeground(QPainter *painter, const QRectF &rect) override;
    void contextMenuEvent(QGraphicsSceneContextMenuEvent *contextMenuEvent) override;
    void dragEnterEvent(QGraphicsSceneDragDropEvent *event) override;
    void dragMoveEvent(QGraphicsSceneDragDropEvent *event) override;
    void dropEvent(QGraphicsSceneDragDropEvent *event) override;

private:
    void setCursor(const QCursor &);
    QPointF getSnappedGraphicsItem(QGraphicsItem *item, QPointF moveDestination);
    double m_zoom;
    QGraphicsItem *m_selectedItem{nullptr};
    resizeModes m_resizeMode{NoResize};
    resizeModes m_possibleAction{NoResize};
    QPointF m_sceneClickPoint;
    QPointF m_selectedItemInitialPos;
    TITLETOOL m_tool{TITLE_RECTANGLE};
    QPointF m_clickPoint;
    QPointF m_dragPoint;
    int m_dragStartRadius;
    int m_fontSize;
    int m_gridSize{20};
    bool m_createdText{false};
    bool m_moveStarted{false};
    bool m_pan{false};
    int m_frameWidth;
    int m_frameHeight;
    bool m_dragAllowed{false};
    // Snap guide lines are drawn in drawForeground() instead of being added
    // as QGraphicsLineItems: creating/deleting scene items on every mouse
    // move churned the BSP index and forced extra dirty-region work.
    QLineF m_snapLineX;
    QLineF m_snapLineY;
    bool m_snapLineXValid{false};
    bool m_snapLineYValid{false};
    bool m_snapLineXDotted{false};
    bool m_snapLineYDotted{false};
    void clearSnapPreviews();
    // Last cursor pushed to the views, to skip redundant setCursor() calls
    // on every hover mouse-move.
    Qt::CursorShape m_lastCursorShape{Qt::ArrowCursor};
    bool m_lastCursorValid{false};

Q_SIGNALS:
    void itemMoved();
    void sceneZoom(bool);
    void newRect(QGraphicsRectItem *);
    void newEllipse(QGraphicsEllipseItem *);
    void newText(MyTextItem *);
    void scalePixmap(QGraphicsItem *item, double scalex, double scaley, resizeModes resize, bool center = false);
    void actionFinished();
    void doubleClickEvent();
    void copy();
    void paste();
    void addImage(const QUrl &url, const QPoint p);
};
