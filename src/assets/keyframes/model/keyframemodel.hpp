/*
    SPDX-FileCopyrightText: 2017 Nicolas Carion
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "assets/model/assetparametermodel.hpp"
#include "definitions.h"
#include "undohelper.hpp"
#include "utils/gentime.h"

#include <QAbstractListModel>
#include <QColor>
#include <QPointF>
#include <QReadWriteLock>
#include <QRect>
#include <QtGlobal>

#include <framework/mlt_version.h>

#include <map>
#include <memory>

class AssetParameterModel;
class DocUndoStack;
class EffectItemModel;

Q_DECLARE_METATYPE(KeyframeType::KeyframeEnum)
using Keyframe = std::pair<GenTime, KeyframeType::KeyframeEnum>;

/** @class KeyframeModel
    @brief This class is the model for a list of keyframes.
   A keyframe is defined by a time, a type and a value
   We store them in a sorted fashion using a std::map
 */
class KeyframeModel : public QAbstractListModel
{
    Q_OBJECT

public:
    friend class KdenliveTests;
    /** @brief Construct a keyframe list bound to the given effect
       @param init_value is the value taken by the param at time 0.
       @param model is the asset this parameter belong to
       @param index is the index of this parameter in its model
     */
    explicit KeyframeModel(std::weak_ptr<AssetParameterModel> model, const QModelIndex &index, std::weak_ptr<DocUndoStack> undo_stack, int in = -1,
                           int out = -1, QObject *parent = nullptr);

    enum {
        TypeRole = Qt::UserRole + 1,
        PosRole,
        FrameRole,
        ValueRole,
        NormalizedValueRole,
        SelectedRole,
        ActiveRole,
        MoveOnlyRole,
        PercentPositionRole,
        DescriptionRole
    };
    friend class KeyframeModelList;
    friend class KeyframeContainer;
    friend class KeyframeImport;
    friend class AssetMultiKeyframeCommand;
    static KeyframeType::KeyframeEnum convertFromMltType(mlt_keyframe_type type);

protected:
    /** @brief These methods should ONLY be called by keyframemodellist to ensure synchronisation
     *  with keyframes from other parameters */
    /** @brief Adds a keyframe at the given position. If there is already one then we update it.
       @param pos defines the position of the keyframe, relative to the clip
       @param type is the type of the keyframe.
     */
    bool addKeyframe(GenTime pos, KeyframeType::KeyframeEnum type, QVariant value);
    bool addKeyframe(int frame, double normalizedValue);
    /** @brief Same function but accumulates undo/redo
       @param notify: if true, send a signal to model
     */
    bool addKeyframe(GenTime pos, KeyframeType::KeyframeEnum type, QVariant value, bool notify, Fun &undo, Fun &redo);

    /** @brief Removes the keyframe at the given position. */
    bool removeKeyframe(int frame);
    bool moveKeyframe(int oldPos, int pos, QVariant newVal, bool logUndo);
    /** @brief Duplicate a keyframe at the given position. */
    bool duplicateKeyframe(GenTime srcPos, GenTime dstPos, Fun &undo, Fun &redo);
    bool removeKeyframe(GenTime pos);
    /** @brief Delete all the keyframes of the model */
    bool removeAllKeyframes();
    bool removeAllKeyframes(Fun &undo, Fun &redo);
    bool removeNextKeyframes(GenTime pos, Fun &undo, Fun &redo);
    QList<GenTime> getKeyframePos() const;
    /** @brief Same function but accumulates undo/redo */
    bool removeKeyframe(GenTime pos, Fun &undo, Fun &redo, bool notify = true, bool updateSelection = true, bool allowedToFail = false);

public:
    /** @brief moves a keyframe
       @param oldPos is the old position of the keyframe
       @param pos defines the new position of the keyframe, relative to the clip
       @param logUndo if true, then an undo object is created
    */
    bool moveKeyframe(int oldPos, int pos, bool logUndo);
    bool offsetKeyframes(int oldPos, int pos, bool logUndo);
    bool moveKeyframe(GenTime oldPos, GenTime pos, QVariant newVal, bool logUndo);
    bool moveKeyframe(GenTime oldPos, GenTime pos, const QVariant &newVal, bool logUndo, Fun &undo, Fun &redo, bool updateView = true,
                      bool allowedToFail = false);
    bool moveKeyframeByIndex(int ix, int pos, Fun &undo, Fun &redo, bool logUndo, bool updateView, bool allowedToFail = false);

    /** @brief updates the value of a keyframe
       @param old is the position of the keyframe
       @param value is the new value of the param
    */
    Q_INVOKABLE bool updateKeyframe(int pos, double newVal, bool logUndo);
    bool updateKeyframe(GenTime pos, QVariant value, bool logUndo);
    bool updateKeyframeType(GenTime pos, int type, Fun &undo, Fun &redo);
    bool updateKeyframe(GenTime pos, const QVariant &value, bool logUndo, Fun &undo, Fun &redo, bool update = true);
    /** @brief updates the value of a keyframe, without any management of undo/redo
       @param pos is the position of the keyframe
       @param value is the new value of the param
    */
    bool directUpdateKeyframe(GenTime pos, QVariant value, bool notify = true);

    /** @brief Returns a keyframe data at given pos
       ok is a return parameter, set to true if everything went good
     */
    Keyframe getKeyframe(const GenTime &pos, bool *ok) const;

    /** @brief Returns true if we only have 1 keyframe
     */
    bool singleKeyframe() const;
    /** @brief Returns the keyframe located after given position.
       If there is a keyframe at given position it is ignored.
       @param ok is a return parameter to tell if a keyframe was found.
    */
    Keyframe getNextKeyframe(const GenTime &pos, bool *ok) const;

    /** @brief Returns the keyframe located before given position.
       If there is a keyframe at given position it is ignored.
       @param ok is a return parameter to tell if a keyframe was found.
    */
    Keyframe getPrevKeyframe(const GenTime &pos, bool *ok) const;

    /** @brief Returns the closest keyframe from given position.
       @param ok is a return parameter to tell if a keyframe was found.
    */
    Keyframe getClosestKeyframe(const GenTime &pos, bool *ok) const;

    /** @brief Returns true if a keyframe exists at given pos
       Notice that add/remove queries are done in real time (gentime), but this request is made in frame
     */
    Q_INVOKABLE bool hasKeyframe(int frame) const;
    Q_INVOKABLE bool hasKeyframe(const GenTime &pos) const;

    Q_INVOKABLE QString realValueFromInternal(double internalValue) const;
    Q_INVOKABLE QString realValue(double normalizedValue) const;

    /** @brief Read the value from the model and update itself accordingly */
    void refresh(int in = -1, int out = -1);
    /** @brief Reset all values to their default */
    void reset();

    /** @brief Return the interpolated value at given pos */
    QVariant getInterpolatedValue(int pos) const;
    QVariant getInterpolatedValue(const GenTime &pos) const;
    /** @brief Typed variants of getInterpolatedValue() for the per-frame
       effect-stack refresh: same values, but without formatting the result
       to a string (QString::arg / colorToString) only for the caller to
       split() and parse it back on every frame of playback/scrub.
       Return false (outputs set to the same defaults the string path
       produced) when there is no value at @p pos. @p opacity is -1 when
       the parameter has no opacity component. */
    bool getInterpolatedRect(int pos, QRect &rect, double &opacity) const;
    bool getInterpolatedPoint(int pos, QPointF &point) const;
    bool getInterpolatedColor(int pos, QColor &color) const;
    QVariant updateInterpolated(const QVariant &interpValue, double val);
    /** @brief Return the real value from a normalized one */
    QVariant getNormalizedValue(double newVal) const;
    /** @brief Set or add a keyframe to selection */
    Q_INVOKABLE void setSelectedKeyframe(int ix, bool add);
    void setSelectedKeyframes(QVector<int> selection);

    Q_INVOKABLE int activeKeyframe() const;
    Q_INVOKABLE void setActiveKeyframe(int ix);
    int getIndexForPos(const GenTime pos) const;
    GenTime getPosAtIndex(int ix) const;
    int getKeyframeTypeAtPos(GenTime pos) const;
    Q_INVOKABLE int getKeyframeTypeAtFrame(int frame) const;

    // Mandatory overloads
    Q_INVOKABLE QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    static QList<QPoint> getRanges(const QString &animData, const std::shared_ptr<AssetParameterModel> &model);
    static std::shared_ptr<Mlt::Properties> getAnimation(std::shared_ptr<AssetParameterModel> model, const QString &animData, int duration = 0);
    static const QString getAnimationStringWithOffset(std::shared_ptr<AssetParameterModel> model, const QString &animData, int offset, int duration,
                                                      ParamType paramType, bool useOpacity = true);
    static const QString getIconByKeyframeType(KeyframeType::KeyframeEnum type);
    /** @brief Returns the MLT keyframe separator for a type, like ~= or |= */
    static const QString getSeparatorForKeyframeType(mlt_keyframe_type type);
    static void initKeyframeTypes();
    static const QMap<KeyframeType::KeyframeEnum, QString> getKeyframeTypes();
    /** @brief Used for testing */
    int keyframesCount() const;
    QList<QVariant> testSerializeKeyframes() const;

protected:
    /** @brief Helper function that generate a lambda to change type / value of given keyframe */
    Fun updateKeyframe_lambda(GenTime pos, KeyframeType::KeyframeEnum type, const QVariant &value, bool notify, bool logUndo);

    /** @brief Helper function that generate a lambda to add given keyframe */
    Fun addKeyframe_lambda(GenTime pos, KeyframeType::KeyframeEnum type, const QVariant &value, bool notify);

    /** @brief Helper function that generate a lambda to remove given keyframe */
    Fun deleteKeyframe_lambda(GenTime pos, bool notify);

    /** @brief Connects the signals of this object */
    void setup();

    /** @brief Commit the modification to the model */
    void sendModification();

    /** @brief returns the keyframes as a Mlt Anim Property string.
        It is defined as pairs of frame and value, separated by ;
        Example : "0|=50; 50|=100; 100=200; 200~=60;"
        Spaces are ignored by Mlt.
        |= represents a discrete keyframe, = a linear one and ~= a Catmull-Rom spline
    */
    QString getAnimProperty() const;
    QString getRotoProperty() const;

    /** @brief this function clears all existing keyframes, and reloads its data from the string passed */
    void resetAnimProperty(const QString &prop);
    /** @brief this function does the opposite of getAnimProperty: given a MLT representation of an animation, build the corresponding model */
    void parseAnimProperty(const QString &prop, int in, int out, Fun &undo, Fun &redo);
    void parseRotoProperty(const QString &prop);

protected:
    std::weak_ptr<AssetParameterModel> m_model;
    std::weak_ptr<DocUndoStack> m_undoStack;
    QPersistentModelIndex m_index;

private:
    ParamType m_paramType;
    /** @brief This is a lock that ensures safety in case of concurrent access */
    mutable QReadWriteLock m_lock;

    std::map<GenTime, std::pair<KeyframeType::KeyframeEnum, QVariant>> m_keyframeList;
    // Row -> iterator cache: data()/getPosAtIndex() are called per delegate in
    // (mostly) increasing row order, and std::advance from begin() each time made
    // a full delegate sweep O(N^2) node hops. Invalidated at every structural
    // mutation site in keyframemodel.cpp (add/delete/move lambdas, roto clear,
    // refresh/reset); value-only updates keep map iterators valid.
    mutable int m_cachedRow{-1};
    mutable std::map<GenTime, std::pair<KeyframeType::KeyframeEnum, QVariant>>::const_iterator m_cachedIt;
    std::map<GenTime, std::pair<KeyframeType::KeyframeEnum, QVariant>>::const_iterator iteratorAtRow(int row) const;
    void invalidateRowCache() const { m_cachedRow = -1; }
    // Static parameter metadata (XML-defined: name/min/max/factor/default/scale/
    // decimals/suffix/opacity never change for a given index). Reading them via
    // AssetParameterModel::data() re-parses the XML attribute on every call, and
    // NormalizedValueRole alone did that 6x per delegate evaluation. Loaded lazily,
    // dropped on refresh(). ParentIn/ParentDuration are NOT cached (trim/move).
    struct ParamMeta {
        bool loaded{false};
        QString name;
        QByteArray nameUtf8;
        double min{0.};
        double max{0.};
        double factor{1.};
        double norm{0.};
        int logRole{0};
        int decimals{0};
        QString suffix;
        bool opacity{true};
        // '%' (percentage) format of the MLT animation string, -1 = unknown.
        // Scanning the whole animation string for '%' on every interpolated
        // rect query is O(string length) per frame; reset on structural edits.
        mutable int hasPercentage{-1};
    };
    mutable ParamMeta m_meta;
    bool loadParamMeta() const;
    bool moveOneKeyframe(GenTime oldPos, GenTime pos, QVariant newVal, bool logUndo, Fun &undo, Fun &redo, bool updateView = true, bool allowedToFail = false);
    /** @brief update MLT keyframe value to reflect our model change */
    void updateMltKeyframeValue(std::shared_ptr<AssetParameterModel> model, const QString &paramName, GenTime pos, QVariant value,
                                KeyframeType::KeyframeEnum type);
    /** @brief Returns a user formatted value */
    QString visibleValue(QVariant sourceValue) const;
    /** @brief Get wanted keyframe type for a specific position */
    KeyframeType::KeyframeEnum getKeyframeTypeForPos(const GenTime pos);

Q_SIGNALS:
    void modelChanged();
    void refreshModel();
    void requestModelUpdate(const QModelIndex &, const QModelIndex &, const QVector<int> &);

public:
    // this is to enable for range loops
    auto begin() -> decltype(m_keyframeList.begin()) { return m_keyframeList.begin(); }
    auto end() -> decltype(m_keyframeList.end()) { return m_keyframeList.end(); }
};
// Q_DECLARE_METATYPE(KeyframeModel *)
