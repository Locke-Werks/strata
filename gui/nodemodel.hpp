#pragma once

#include <QAbstractItemModel>
#include <QHash>
#include <QSet>

#include "strata/model.hpp"

// Tree model over strata::Node. Lazy nodes report children only after
// fetchMore has run ensureExpanded, so a huge mdat or Cluster run is parsed
// when the user opens it, not when the file loads.
class NodeModel : public QAbstractItemModel {
    Q_OBJECT
public:
    enum Column { ColName, ColOffset, ColSize, ColDiag, ColCount };

    explicit NodeModel(QObject* parent = nullptr);

    void setAnalysis(strata::Analysis* a);
    [[nodiscard]] strata::Node* nodeFrom(const QModelIndex& idx) const;
    // Index for a node anywhere in the tree, fetching every ancestor so the
    // view can expand down to it.
    QModelIndex indexFor(strata::Node* n);

    QModelIndex index(int row, int column, const QModelIndex& parent = {}) const override;
    QModelIndex parent(const QModelIndex& child) const override;
    int rowCount(const QModelIndex& parent = {}) const override;
    int columnCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& idx, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation o, int role = Qt::DisplayRole) const override;
    bool hasChildren(const QModelIndex& parent = {}) const override;
    bool canFetchMore(const QModelIndex& parent) const override;
    void fetchMore(const QModelIndex& parent) override;

private:
    [[nodiscard]] bool isLazyUnfetched(const strata::Node* n) const;
    [[nodiscard]] int rowOf(const strata::Node* n) const;

    strata::Analysis* a_ = nullptr;
    strata::Node* root_ = nullptr;
    QSet<const strata::Node*> fetched_;
    mutable QSet<const strata::Node*> seenLazy_;
    // Sibling lists can run to many thousands of entries (TS packets), so the
    // row of each node is cached the first time its siblings are scanned.
    mutable QHash<const strata::Node*, int> rows_;
};
