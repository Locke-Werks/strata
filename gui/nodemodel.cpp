#include "nodemodel.hpp"

#include <QApplication>
#include <QBrush>
#include <QColor>
#include <QFont>
#include <QFontDatabase>
#include <QLocale>
#include <QStyle>

#include <algorithm>
#include <vector>

using strata::Node;

NodeModel::NodeModel(QObject* parent) : QAbstractItemModel(parent) {}

void NodeModel::setAnalysis(strata::Analysis* a) {
    beginResetModel();
    a_ = a;
    root_ = a ? a->root.get() : nullptr;
    fetched_.clear();
    seenLazy_.clear();
    rows_.clear();
    endResetModel();
}

Node* NodeModel::nodeFrom(const QModelIndex& idx) const {
    return idx.isValid() ? static_cast<Node*>(idx.internalPointer()) : nullptr;
}

// A node is lazy for the model until the model has announced its children.
// nodeAt can expand a node behind the model's back, so "seen lazy" is
// remembered rather than read from Node::expanded each time.
bool NodeModel::isLazyUnfetched(const Node* n) const {
    if (fetched_.contains(n)) return false;
    if (!n->expanded) {
        seenLazy_.insert(n);
        return true;
    }
    return seenLazy_.contains(n);
}

int NodeModel::rowOf(const Node* n) const {
    if (!n->parent) return 0;
    if (auto it = rows_.constFind(n); it != rows_.cend()) return *it;
    const auto& sibs = n->parent->children;
    int found = 0;
    for (int i = 0; i < static_cast<int>(sibs.size()); ++i) {
        rows_.insert(sibs[i].get(), i);
        if (sibs[i].get() == n) found = i;
    }
    return found;
}

QModelIndex NodeModel::index(int row, int column, const QModelIndex& parent) const {
    if (!root_ || row < 0 || column < 0 || column >= ColCount) return {};
    if (!parent.isValid()) {
        if (row != 0) return {};
        if (!root_->expanded) seenLazy_.insert(root_);
        return createIndex(0, column, root_);
    }
    Node* p = nodeFrom(parent);
    if (row >= static_cast<int>(p->children.size())) return {};
    Node* c = p->children[row].get();
    rows_.insert(c, row);
    if (!c->expanded) seenLazy_.insert(c);
    return createIndex(row, column, c);
}

QModelIndex NodeModel::parent(const QModelIndex& child) const {
    Node* n = nodeFrom(child);
    if (!n || !n->parent) return {};
    return createIndex(rowOf(n->parent), 0, n->parent);
}

int NodeModel::rowCount(const QModelIndex& parent) const {
    if (!root_) return 0;
    if (!parent.isValid()) return 1;
    if (parent.column() != 0) return 0;
    Node* n = nodeFrom(parent);
    if (isLazyUnfetched(n)) return 0;
    return static_cast<int>(n->children.size());
}

int NodeModel::columnCount(const QModelIndex&) const { return ColCount; }

bool NodeModel::hasChildren(const QModelIndex& parent) const {
    if (!parent.isValid()) return root_ != nullptr;
    Node* n = nodeFrom(parent);
    if (isLazyUnfetched(n)) return true;
    return !n->children.empty();
}

bool NodeModel::canFetchMore(const QModelIndex& parent) const {
    if (!parent.isValid()) return false;
    return isLazyUnfetched(nodeFrom(parent));
}

void NodeModel::fetchMore(const QModelIndex& parent) {
    Node* n = nodeFrom(parent);
    if (!n || fetched_.contains(n)) return;
    n->ensureExpanded();
    const int count = static_cast<int>(n->children.size());
    if (count > 0) beginInsertRows(parent, 0, count - 1);
    fetched_.insert(n);
    if (count > 0) endInsertRows();
    else {
        // Nothing inside after all: let the view drop the expander.
        emit dataChanged(parent, parent);
    }
}

QModelIndex NodeModel::indexFor(Node* n) {
    if (!n || !root_) return {};
    std::vector<Node*> chain;
    for (Node* p = n; p; p = p->parent) chain.push_back(p);
    if (chain.back() != root_) return {};
    std::reverse(chain.begin(), chain.end());
    QModelIndex idx = index(0, 0);
    for (size_t i = 1; i < chain.size(); ++i) {
        if (canFetchMore(idx)) fetchMore(idx);
        idx = index(rowOf(chain[i]), 0, idx);
        if (!idx.isValid()) return {};
    }
    return idx;
}

static QString nodeTitle(const Node* n) {
    QString s = QString::fromStdString(n->name);
    if (s.isEmpty()) s = QString::fromStdString(n->kind);
    if (!n->label.empty()) s += QStringLiteral("   ") + QString::fromStdString(n->label);
    if (n->truncated) s += QStringLiteral("   [truncated]");
    return s;
}

QVariant NodeModel::data(const QModelIndex& idx, int role) const {
    const Node* n = nodeFrom(idx);
    if (!n) return {};
    const int col = idx.column();

    switch (role) {
        case Qt::DisplayRole:
            switch (col) {
                case ColName: return nodeTitle(n);
                case ColOffset:
                    return QStringLiteral("0x") +
                           QString::number(n->range.offset, 16).toUpper().rightJustified(8, QLatin1Char('0'));
                case ColSize: return QLocale::system().toString(static_cast<qulonglong>(n->range.size));
                case ColDiag:
                    return n->diagnostics.empty() ? QVariant{} : QVariant(static_cast<int>(n->diagnostics.size()));
            }
            break;
        case Qt::ToolTipRole: {
            QString path = QString::fromStdString(n->path());
            if (path.isEmpty()) path = QStringLiteral("/");
            QString tip = QStringLiteral("%1\nkind: %2\nheader: %3 bytes")
                              .arg(path, QString::fromStdString(n->kind))
                              .arg(n->headerSize);
            if (!n->expanded) tip += QStringLiteral("\n(not parsed yet: expand to parse)");
            if (a_ && col == ColDiag) {
                for (int d : n->diagnostics)
                    if (d >= 0 && d < static_cast<int>(a_->diagnostics.size()))
                        tip += QStringLiteral("\n- ") + QString::fromStdString(a_->diagnostics[d].title);
            }
            return tip;
        }
        case Qt::FontRole:
            if (col == ColOffset || col == ColSize) return QFontDatabase::systemFont(QFontDatabase::FixedFont);
            if (col == ColName && !n->expanded) {
                QFont f;
                f.setItalic(true);
                return f;
            }
            break;
        case Qt::ForegroundRole:
            if (col == ColName && n->truncated) return QBrush(QColor(0xff, 0x7a, 0x7a));
            if (col == ColDiag && a_) {
                bool err = false;
                for (int d : n->diagnostics)
                    if (d >= 0 && d < static_cast<int>(a_->diagnostics.size()) &&
                        a_->diagnostics[d].severity == strata::Severity::Error)
                        err = true;
                return QBrush(err ? QColor(0xff, 0x6b, 0x6b) : QColor(0xf0, 0xc0, 0x50));
            }
            break;
        case Qt::DecorationRole:
            if (col == ColDiag && !n->diagnostics.empty() && a_) {
                auto worst = strata::Severity::Info;
                for (int d : n->diagnostics)
                    if (d >= 0 && d < static_cast<int>(a_->diagnostics.size()))
                        worst = std::max(worst, a_->diagnostics[d].severity);
                auto sp = worst == strata::Severity::Error     ? QStyle::SP_MessageBoxCritical
                          : worst == strata::Severity::Warning ? QStyle::SP_MessageBoxWarning
                                                               : QStyle::SP_MessageBoxInformation;
                return QApplication::style()->standardIcon(sp);
            }
            break;
        case Qt::TextAlignmentRole:
            if (col == ColSize) return QVariant(Qt::AlignRight | Qt::AlignVCenter);
            break;
    }
    return {};
}

QVariant NodeModel::headerData(int section, Qt::Orientation o, int role) const {
    if (o != Qt::Horizontal || role != Qt::DisplayRole) return {};
    switch (section) {
        case ColName: return tr("Structure");
        case ColOffset: return tr("Offset");
        case ColSize: return tr("Size");
        case ColDiag: return tr("Issues");
    }
    return {};
}
