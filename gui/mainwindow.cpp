#include "mainwindow.hpp"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QPainter>
#include <QProgressBar>
#include <QSettings>
#include <QSplitter>
#include <QStatusBar>
#include <QStyledItemDelegate>
#include <QTabWidget>
#include <QTableWidget>
#include <QTreeView>
#include <QTreeWidget>
#include <QtConcurrent>

#include <format>
#include <functional>

#include "demo.hpp"
#include "hexview.hpp"
#include "nodemodel.hpp"
#include "strata/report.hpp"

using namespace strata;

namespace {

constexpr int kMaxRecent = 10;
const QColor kAccent(0xd6, 0x26, 0x2a);

QString qs(const std::string& s) { return QString::fromStdString(s); }

QString hexOff(uint64_t v) { return QStringLiteral("0x") + QString::number(v, 16).toUpper(); }

QString rangeText(const std::optional<ByteRange>& r) {
    if (!r) return {};
    return QStringLiteral("%1 +%2").arg(hexOff(r->offset)).arg(r->size);
}

QString rawText(const FieldValue& v) {
    struct V {
        QString operator()(std::monostate) const { return {}; }
        QString operator()(bool b) const { return b ? QStringLiteral("true") : QStringLiteral("false"); }
        QString operator()(int64_t i) const { return QString::number(i); }
        QString operator()(uint64_t u) const {
            return QStringLiteral("%1 (%2)").arg(u).arg(hexOff(u));
        }
        QString operator()(double d) const { return QString::number(d, 'g', 17); }
        QString operator()(const std::string& s) const { return QStringLiteral("\"%1\"").arg(qs(s)); }
    };
    return std::visit(V{}, v);
}

QString fieldDisplay(const Field& f) { return f.display.empty() ? qs(displayOf(f.value)) : qs(f.display); }

QIcon severityIcon(Severity s) {
    auto sp = s == Severity::Error     ? QStyle::SP_MessageBoxCritical
              : s == Severity::Warning ? QStyle::SP_MessageBoxWarning
                                       : QStyle::SP_MessageBoxInformation;
    return QApplication::style()->standardIcon(sp);
}

constexpr int kRoleTierRole = Qt::UserRole + 10;

// Declared roles get a solid badge, inferred ones an outline in italics, so an
// inference never reads as a fact even at a glance.
class TierDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    void paint(QPainter* p, const QStyleOptionViewItem& opt, const QModelIndex& idx) const override {
        const QVariant tier = idx.data(kRoleTierRole);
        if (!tier.isValid()) return QStyledItemDelegate::paint(p, opt, idx);
        QStyleOptionViewItem o(opt);
        initStyleOption(&o, idx);
        o.text.clear();
        QApplication::style()->drawControl(QStyle::CE_ItemViewItem, &o, p, o.widget);
        const bool declared = tier.toInt() == static_cast<int>(RoleTier::Declared);
        const QString text = declared ? QStringLiteral("DECLARED") : QStringLiteral("inferred");
        QFont f = opt.font;
        f.setPointSizeF(f.pointSizeF() * 0.9);
        f.setBold(declared);
        f.setItalic(!declared);
        const QFontMetrics fm(f);
        QRect badge(opt.rect.left() + 4, opt.rect.top() + 2, fm.horizontalAdvance(text) + 14, opt.rect.height() - 4);
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        p->setFont(f);
        if (declared) {
            p->setPen(Qt::NoPen);
            p->setBrush(kAccent);
            p->drawRoundedRect(badge, 4, 4);
            p->setPen(Qt::white);
        } else {
            p->setPen(QPen(kAccent.lighter(130), 1, Qt::DashLine));
            p->setBrush(Qt::NoBrush);
            p->drawRoundedRect(QRectF(badge).adjusted(0.5, 0.5, -0.5, -0.5), 4, 4);
            p->setPen(kAccent.lighter(150));
        }
        p->drawText(badge, Qt::AlignCenter, text);
        p->restore();
    }
};

LoadResult runLoad(const QString& path, bool demo) {
    LoadResult r;
    const std::string utf8 = path.toStdString();
    try {
        std::unique_ptr<Session> s = demo ? buildDemoSession(utf8) : analyzeFile(utf8);
        r.session = std::shared_ptr<Session>(std::move(s));
    } catch (const std::exception& e) {
        r.error = QString::fromUtf8(e.what());
    } catch (...) {
        r.error = QStringLiteral("unknown error");
    }
    return r;
}

}  // namespace

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent) {
    setWindowTitle(QStringLiteral("Strata"));
    setAcceptDrops(true);
    buildUi();
    buildMenus();
    connect(&watcher_, &QFutureWatcher<LoadResult>::finished, this, &MainWindow::onLoaded);

    QSettings st;
    if (!restoreGeometry(st.value("window/geometry").toByteArray())) resize(1400, 900);
    restoreState(st.value("window/state").toByteArray());
    hsplit_->restoreState(st.value("window/hsplit").toByteArray());
    vsplit_->restoreState(st.value("window/vsplit").toByteArray());
    streamSplit_->restoreState(st.value("window/streamsplit").toByteArray());
}

MainWindow::~MainWindow() {
    // A load still running holds no pointer into this window; just let it
    // finish and drop its result.
    watcher_.disconnect();
    watcher_.waitForFinished();
    clearViews();
}

void MainWindow::buildUi() {
    const QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);

    model_ = new NodeModel(this);
    tree_ = new QTreeView;
    tree_->setModel(model_);
    tree_->setUniformRowHeights(true);
    tree_->setSelectionMode(QAbstractItemView::SingleSelection);
    tree_->setContextMenuPolicy(Qt::ActionsContextMenu);
    tree_->header()->setStretchLastSection(false);
    tree_->header()->setSectionResizeMode(NodeModel::ColName, QHeaderView::Stretch);
    tree_->header()->setSectionResizeMode(NodeModel::ColOffset, QHeaderView::ResizeToContents);
    tree_->header()->setSectionResizeMode(NodeModel::ColSize, QHeaderView::ResizeToContents);
    tree_->header()->setSectionResizeMode(NodeModel::ColDiag, QHeaderView::ResizeToContents);
    connect(tree_->selectionModel(), &QItemSelectionModel::currentChanged, this, &MainWindow::onTreeSelection);

    fields_ = new QTableWidget(0, 5);
    fields_->setHorizontalHeaderLabels({tr("Name"), tr("Value"), tr("Raw"), tr("Bytes"), tr("Note")});
    fields_->setSelectionBehavior(QAbstractItemView::SelectRows);
    fields_->setSelectionMode(QAbstractItemView::SingleSelection);
    fields_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    fields_->verticalHeader()->hide();
    fields_->horizontalHeader()->setStretchLastSection(true);
    fields_->setWordWrap(false);
    connect(fields_, &QTableWidget::itemSelectionChanged, this, &MainWindow::onFieldSelection);

    streams_ = new QTableWidget(0, 8);
    streams_->setHorizontalHeaderLabels(
        {tr("#"), tr("ID"), tr("Kind"), tr("Codec"), tr("Tag"), tr("Lang"), tr("Name"), tr("Details")});
    streams_->setSelectionBehavior(QAbstractItemView::SelectRows);
    streams_->setSelectionMode(QAbstractItemView::SingleSelection);
    streams_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    streams_->verticalHeader()->hide();
    streams_->horizontalHeader()->setStretchLastSection(true);
    connect(streams_, &QTableWidget::itemSelectionChanged, this, &MainWindow::onStreamSelection);
    streamDetail_ = new QTreeWidget;
    streamDetail_->setHeaderLabels({tr("Parameter"), tr("Value"), tr("Bytes")});
    streamDetail_->setItemDelegateForColumn(1, new TierDelegate(streamDetail_));
    streamSplit_ = new QSplitter(Qt::Vertical);
    streamSplit_->addWidget(streams_);
    streamSplit_->addWidget(streamDetail_);

    roles_ = new QTreeWidget;
    roles_->setHeaderLabels({tr("Stream"), tr("Role"), tr("Tier"), tr("Confidence"), tr("Rule")});
    roles_->setItemDelegateForColumn(2, new TierDelegate(roles_));
    roles_->header()->setStretchLastSection(true);

    diags_ = new QTreeWidget;
    diags_->setHeaderLabels({tr("Severity"), tr("Issue"), tr("Stream"), tr("Bytes")});
    diags_->header()->setStretchLastSection(false);
    diags_->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    diags_->setWordWrap(true);
    connect(diags_, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem* it) { onDiagnosticActivated(it); });
    connect(diags_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* it) { onDiagnosticActivated(it); });

    tabs_ = new QTabWidget;
    tabs_->addTab(fields_, tr("Fields"));
    tabs_->addTab(streamSplit_, tr("Streams"));
    tabs_->addTab(roles_, tr("Roles"));
    tabs_->addTab(diags_, tr("Diagnostics"));

    hex_ = new HexView;
    hex_->setFont(mono);
    connect(hex_, &HexView::byteActivated, this, &MainWindow::onHexByte);

    vsplit_ = new QSplitter(Qt::Vertical);
    vsplit_->addWidget(tabs_);
    vsplit_->addWidget(hex_);
    vsplit_->setStretchFactor(0, 2);
    vsplit_->setStretchFactor(1, 3);

    hsplit_ = new QSplitter(Qt::Horizontal);
    hsplit_->addWidget(tree_);
    hsplit_->addWidget(vsplit_);
    hsplit_->setStretchFactor(0, 2);
    hsplit_->setStretchFactor(1, 3);
    setCentralWidget(hsplit_);

    status_ = new QLabel(tr("Drop a media file here, or use File > Open"));
    cursorLabel_ = new QLabel;
    cursorLabel_->setFont(mono);
    busy_ = new QProgressBar;
    busy_->setRange(0, 0);
    busy_->setMaximumWidth(160);
    busy_->setTextVisible(false);
    busy_->hide();
    statusBar()->addWidget(status_, 1);
    statusBar()->addPermanentWidget(busy_);
    statusBar()->addPermanentWidget(cursorLabel_);
}

void MainWindow::buildMenus() {
    QMenu* file = menuBar()->addMenu(tr("&File"));
    file->addAction(tr("&Open..."), QKeySequence::Open, this, [this] {
        QSettings st;
        const QString p = QFileDialog::getOpenFileName(this, tr("Open media file"), st.value("lastDir").toString());
        if (!p.isEmpty()) openFile(p);
    });
    recentMenu_ = file->addMenu(tr("Open &Recent"));
    rebuildRecentMenu();
    exportMenu_ = file->addMenu(tr("&Export"));
    exportMenu_->addAction(tr("Report as &JSON..."), this, [this] { exportReport(true); });
    exportMenu_->addAction(tr("Report as &Text..."), this, [this] { exportReport(false); });
    exportMenu_->setEnabled(false);
    file->addSeparator();
    file->addAction(tr("E&xit"), QKeySequence::Quit, this, &QWidget::close);

    QMenu* edit = menuBar()->addMenu(tr("&Edit"));
    edit->addAction(tr("&Copy"), QKeySequence::Copy, this, &MainWindow::copyContextual);
    auto* copyPath = edit->addAction(tr("Copy Node &Path"), QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_C), this,
                                     &MainWindow::copyNodePath);
    auto* copyField = edit->addAction(tr("Copy &Field Value"), this, &MainWindow::copyFieldValue);
    auto* copyHexA = edit->addAction(tr("Copy &Hex Selection"), this, &MainWindow::copyHex);
    edit->addSeparator();
    edit->addAction(tr("&Go to Offset..."), QKeySequence(Qt::CTRL | Qt::Key_G), this, &MainWindow::goToOffset);
    tree_->addAction(copyPath);
    fields_->setContextMenuPolicy(Qt::ActionsContextMenu);
    fields_->addAction(copyField);
    hex_->setContextMenuPolicy(Qt::ActionsContextMenu);
    hex_->addAction(copyHexA);

    // Not in any menu on purpose: a developer aid for exercising the views
    // without a working container parser.
    auto* demo = new QAction(tr("Load demo analysis"), this);
    demo->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::ALT | Qt::Key_D));
    connect(demo, &QAction::triggered, this, [this] {
        const QString p = QFileDialog::getOpenFileName(this, tr("Demo over file"));
        if (!p.isEmpty()) openDemo(p);
    });
    addAction(demo);
}

void MainWindow::openFile(const QString& path) { startLoad(path, false); }
void MainWindow::openDemo(const QString& path) { startLoad(path, true); }

void MainWindow::startLoad(const QString& path, bool demo) {
    const QString abs = QFileInfo(path).absoluteFilePath();
    const int gen = ++loadGeneration_;
    setBusy(true, tr("Analyzing %1...").arg(QFileInfo(abs).fileName()));
    watcher_.setProperty("gen", gen);
    watcher_.setProperty("path", abs);
    watcher_.setProperty("demo", demo);
    watcher_.setFuture(QtConcurrent::run([abs, demo] { return runLoad(abs, demo); }));
}

void MainWindow::onLoaded() {
    if (watcher_.property("gen").toInt() != loadGeneration_) return;
    setBusy(false);
    LoadResult r = watcher_.result();
    const QString path = watcher_.property("path").toString();
    if (!r.session) {
        status_->setText(tr("Could not open %1").arg(QFileInfo(path).fileName()));
        QMessageBox::warning(this, tr("Strata"), tr("Could not analyze\n%1\n\n%2").arg(path, r.error));
        return;
    }
    setSession(std::move(r.session), path);
    if (!watcher_.property("demo").toBool()) addRecent(path);
}

void MainWindow::setBusy(bool busy, const QString& what) {
    busy_->setVisible(busy);
    if (busy) status_->setText(what);
    menuBar()->setEnabled(!busy);
    setCursor(busy ? Qt::BusyCursor : Qt::ArrowCursor);
}

void MainWindow::clearViews() {
    // Views hold raw pointers into the session; detach them before it goes.
    hex_->setSource(nullptr);
    model_->setAnalysis(nullptr);
    fields_->setRowCount(0);
    streams_->setRowCount(0);
    streamDetail_->clear();
    roles_->clear();
    diags_->clear();
}

void MainWindow::setSession(std::shared_ptr<Session> s, const QString& path) {
    clearViews();
    session_ = std::move(s);
    currentPath_ = path;
    Analysis& a = session_->analysis;
    model_->setAnalysis(&a);
    hex_->setSource(session_->source.get());
    populateStreams();
    populateRoles();
    populateDiagnostics();
    tabs_->setTabText(1, tr("Streams (%1)").arg(a.streams.size()));
    tabs_->setTabText(2, tr("Roles (%1)").arg(a.roles.size()));
    tabs_->setTabText(3, tr("Diagnostics (%1)").arg(a.diagnostics.size()));
    exportMenu_->setEnabled(true);
    setWindowTitle(QStringLiteral("%1 - Strata").arg(QFileInfo(path).fileName()));
    status_->setText(QStringLiteral("%1   %2 bytes   %3 streams")
                         .arg(qs(a.formatDetail.empty() ? a.format : a.formatDetail))
                         .arg(QLocale::system().toString(static_cast<qulonglong>(a.fileSize)))
                         .arg(a.streams.size()));
    const QModelIndex rootIdx = model_->index(0, 0);
    tree_->expand(rootIdx);
    tree_->setCurrentIndex(rootIdx);
}

void MainWindow::populateStreams() {
    const auto& ss = session_->analysis.streams;
    streams_->setRowCount(static_cast<int>(ss.size()));
    for (int i = 0; i < static_cast<int>(ss.size()); ++i) {
        const Stream& s = ss[i];
        QString details;
        if (s.width && s.height) details = QStringLiteral("%1x%2").arg(*s.width).arg(*s.height);
        if (s.frameRate) details += QStringLiteral(" %1 fps").arg(*s.frameRate, 0, 'g', 6);
        if (s.sampleRate) details += QStringLiteral(" %1 Hz").arg(*s.sampleRate);
        if (s.channels) details += QStringLiteral(" %1 ch").arg(*s.channels);
        if (!s.channelLayout.empty()) details += QStringLiteral(" (%1)").arg(qs(s.channelLayout));
        if (s.durationSec) details += QStringLiteral(" %1 s").arg(*s.durationSec, 0, 'f', 3);
        const QStringList cols = {QString::number(s.index), QString::number(s.id), qs(toString(s.kind)), qs(s.codec),
                                  qs(s.codecTag), qs(s.language), qs(s.name), details.trimmed()};
        for (int c = 0; c < cols.size(); ++c) streams_->setItem(i, c, new QTableWidgetItem(cols[c]));
    }
    streams_->resizeColumnsToContents();
}

void MainWindow::populateRoles() {
    const Analysis& a = session_->analysis;
    for (const Role& r : a.roles) {
        auto* it = new QTreeWidgetItem(roles_);
        QString streamText = QString::number(r.stream);
        if (r.stream >= 0 && r.stream < static_cast<int>(a.streams.size()))
            streamText += QStringLiteral(" (%1 %2)").arg(qs(toString(a.streams[r.stream].kind)),
                                                         qs(a.streams[r.stream].codec));
        it->setText(0, streamText);
        it->setText(1, qs(toString(r.kind)));
        it->setData(2, kRoleTierRole, static_cast<int>(r.tier));
        it->setText(3, r.tier == RoleTier::Declared ? tr("stated by file") : QStringLiteral("%1%").arg(r.confidence * 100, 0, 'f', 0));
        it->setText(4, qs(r.rule));
        if (r.tier == RoleTier::Inferred) {
            QFont f = it->font(1);
            f.setItalic(true);
            for (int c : {0, 1, 3, 4}) it->setFont(c, f);
            it->setToolTip(1, tr("Inferred, not stated by the file. Expand for evidence."));
        }
        for (const auto& e : r.evidence) {
            auto* ev = new QTreeWidgetItem(it);
            ev->setText(1, tr("evidence"));
            ev->setText(4, qs(e));
            ev->setFirstColumnSpanned(false);
            ev->setForeground(1, QColor(0x9a, 0x9a, 0x9a));
        }
    }
    for (int c = 0; c < 4; ++c) roles_->resizeColumnToContents(c);
    roles_->setColumnWidth(2, std::max(roles_->columnWidth(2), 110));
}

void MainWindow::populateDiagnostics() {
    const Analysis& a = session_->analysis;
    for (int i = 0; i < static_cast<int>(a.diagnostics.size()); ++i) {
        const Diagnostic& d = a.diagnostics[i];
        auto* it = new QTreeWidgetItem(diags_);
        it->setIcon(0, severityIcon(d.severity));
        it->setText(0, qs(toString(d.severity)));
        it->setText(1, qs(d.title));
        it->setText(2, d.stream >= 0 ? QString::number(d.stream) : QString());
        it->setText(3, rangeText(d.range));
        it->setData(0, Qt::UserRole, i);
        it->setToolTip(1, QStringLiteral("%1\n\n%2").arg(qs(d.id), qs(d.explanation)));
        if (!d.explanation.empty()) {
            auto* ex = new QTreeWidgetItem(it);
            ex->setText(1, qs(d.explanation));
            ex->setData(0, Qt::UserRole, i);
        }
        for (const auto& e : d.evidence) {
            auto* ev = new QTreeWidgetItem(it);
            ev->setText(0, tr("evidence"));
            ev->setText(1, qs(e));
            ev->setForeground(0, QColor(0x9a, 0x9a, 0x9a));
            ev->setData(0, Qt::UserRole, i);
        }
    }
    diags_->resizeColumnToContents(0);
}

Node* MainWindow::currentNode() const { return model_->nodeFrom(tree_->currentIndex()); }

void MainWindow::selectNode(Node* n, bool scrollHex) {
    if (!n) return;
    const QModelIndex idx = model_->indexFor(n);
    if (!idx.isValid()) return;
    selecting_ = !scrollHex;
    tree_->setCurrentIndex(idx);
    tree_->scrollTo(idx);
    selecting_ = false;
    if (currentNode() == n) showNode(n, scrollHex);
}

void MainWindow::onTreeSelection() {
    showNode(currentNode(), !selecting_);
}

void MainWindow::showNode(Node* n, bool scrollHex) {
    fields_->blockSignals(true);
    fields_->setRowCount(0);
    if (!n) {
        fields_->blockSignals(false);
        hex_->setNodeRange(std::nullopt, 0);
        return;
    }
    fields_->setRowCount(static_cast<int>(n->fields.size()));
    const QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    for (int i = 0; i < static_cast<int>(n->fields.size()); ++i) {
        const Field& f = n->fields[i];
        auto* name = new QTableWidgetItem(qs(f.name));
        auto* disp = new QTableWidgetItem(fieldDisplay(f));
        auto* raw = new QTableWidgetItem(rawText(f.value));
        auto* bytes = new QTableWidgetItem(rangeText(f.range));
        auto* note = new QTableWidgetItem(qs(f.note));
        raw->setFont(mono);
        bytes->setFont(mono);
        fields_->setItem(i, 0, name);
        fields_->setItem(i, 1, disp);
        fields_->setItem(i, 2, raw);
        fields_->setItem(i, 3, bytes);
        fields_->setItem(i, 4, note);
    }
    fields_->resizeColumnsToContents();
    fields_->blockSignals(false);
    hex_->setNodeRange(n->range, n->headerSize);
    hex_->setFieldRange(std::nullopt);
    if (scrollHex) hex_->setCursorOffset(n->range.offset, true);
    QString path = qs(n->path());
    cursorLabel_->setText(QStringLiteral("%1  %2 +%3").arg(path.isEmpty() ? QStringLiteral("/") : path,
                                                          hexOff(n->range.offset))
                              .arg(n->range.size));
}

void MainWindow::onFieldSelection() {
    Node* n = currentNode();
    const int row = fields_->currentRow();
    if (!n || row < 0 || row >= static_cast<int>(n->fields.size())) {
        hex_->setFieldRange(std::nullopt);
        return;
    }
    const Field& f = n->fields[row];
    hex_->setFieldRange(f.range);
    if (f.range) hex_->setCursorOffset(f.range->offset, true);
}

void MainWindow::onStreamSelection() {
    streamDetail_->clear();
    if (!session_) return;
    const Analysis& a = session_->analysis;
    const int row = streams_->currentRow();
    if (row < 0 || row >= static_cast<int>(a.streams.size())) return;
    const Stream& s = a.streams[row];

    auto* flags = new QTreeWidgetItem(streamDetail_, {tr("Declared flags")});
    QStringList fl;
    if (s.isDefault) fl << "default";
    if (s.isForced) fl << "forced";
    if (!s.isEnabled) fl << "disabled";
    if (s.hearingImpaired) fl << "hearing-impaired";
    if (s.visualImpaired) fl << "visual-impaired";
    if (s.commentary) fl << "commentary";
    if (s.original) fl << "original";
    flags->setText(1, fl.isEmpty() ? tr("none") : fl.join(QStringLiteral(", ")));
    if (!s.handler.empty()) new QTreeWidgetItem(streamDetail_, {tr("Handler"), qs(s.handler)});
    if (s.timescale) new QTreeWidgetItem(streamDetail_, {tr("Timescale"), QString::number(s.timescale)});
    if (s.sampleCount) new QTreeWidgetItem(streamDetail_, {tr("Samples"), QString::number(*s.sampleCount)});
    if (s.codecConfig) new QTreeWidgetItem(streamDetail_, {tr("Codec config"), {}, rangeText(s.codecConfig)});

    auto* cp = new QTreeWidgetItem(streamDetail_, {tr("Codec parameters (%1)").arg(s.codecParams.size())});
    for (const Field& f : s.codecParams) {
        auto* it = new QTreeWidgetItem(cp, {qs(f.name), fieldDisplay(f), rangeText(f.range)});
        if (!f.note.empty()) it->setToolTip(1, qs(f.note));
    }
    auto* rl = new QTreeWidgetItem(streamDetail_, {tr("Roles")});
    for (const Role& r : a.roles) {
        if (r.stream != s.index) continue;
        auto* it = new QTreeWidgetItem(rl, {qs(toString(r.kind))});
        it->setData(1, kRoleTierRole, static_cast<int>(r.tier));
        for (const auto& e : r.evidence) new QTreeWidgetItem(it, {tr("evidence"), {}, qs(e)});
    }
    if (!s.tags.empty()) {
        auto* tg = new QTreeWidgetItem(streamDetail_, {tr("Tags")});
        for (const auto& [k, v] : s.tags) new QTreeWidgetItem(tg, {qs(k), qs(v)});
    }
    streamDetail_->expandAll();
    streamDetail_->resizeColumnToContents(0);
    streamDetail_->setColumnWidth(1, std::max(streamDetail_->columnWidth(1), 220));
    if (s.node) selectNode(s.node, true);
}

void MainWindow::onDiagnosticActivated(QTreeWidgetItem* item) {
    if (!item || !session_) return;
    const int di = item->data(0, Qt::UserRole).toInt();
    Analysis& a = session_->analysis;
    if (di < 0 || di >= static_cast<int>(a.diagnostics.size())) return;
    const Diagnostic& d = a.diagnostics[di];

    // Prefer the node the diagnostic was attached to; fall back to the range.
    Node* target = nullptr;
    std::function<void(Node&)> find = [&](Node& n) {
        if (target) return;
        for (int x : n.diagnostics)
            if (x == di) {
                target = &n;
                return;
            }
        if (!n.expanded) return;  // never force a lazy parse just to search
        for (auto& c : n.children) find(*c);
    };
    if (a.root) find(*a.root);
    if (!target && d.range && a.root) target = nodeAt(*a.root, d.range->offset);
    if (target) selectNode(target, true);
    if (d.range) {
        hex_->setFieldRange(d.range);
        hex_->setCursorOffset(d.range->offset, true);
    }
}

void MainWindow::onHexByte(uint64_t offset) {
    if (!session_ || !session_->analysis.root) return;
    Node* n = nodeAt(*session_->analysis.root, offset);
    if (n && n != currentNode()) selectNode(n, false);
    // Light up the field under the byte, if the parser recorded field ranges.
    if (Node* cur = currentNode()) {
        for (int i = 0; i < static_cast<int>(cur->fields.size()); ++i) {
            const auto& r = cur->fields[i].range;
            if (r && r->contains(offset)) {
                fields_->blockSignals(true);
                fields_->selectRow(i);
                fields_->blockSignals(false);
                hex_->setFieldRange(r);
                break;
            }
        }
    }
    cursorLabel_->setText(QStringLiteral("offset %1 (%2)").arg(hexOff(offset)).arg(offset));
}

void MainWindow::goToOffset() {
    if (!session_) return;
    bool ok = false;
    QString text = QInputDialog::getText(this, tr("Go to Offset"),
                                         tr("Offset (decimal, or hex with 0x prefix):"), QLineEdit::Normal,
                                         hexOff(hex_->cursorOffset()), &ok)
                       .trimmed();
    if (!ok || text.isEmpty()) return;
    uint64_t off = 0;
    if (text.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive))
        off = text.mid(2).toULongLong(&ok, 16);
    else
        off = text.toULongLong(&ok, 10);
    if (!ok || off >= session_->analysis.fileSize) {
        QMessageBox::information(this, tr("Go to Offset"), tr("Offset out of range."));
        return;
    }
    hex_->setCursorOffset(off, true);
    onHexByte(off);
    hex_->setFocus();
}

void MainWindow::copyContextual() {
    QWidget* f = QApplication::focusWidget();
    if (f == hex_ || (f && hex_->isAncestorOf(f))) return copyHex();
    if (f == fields_) return copyFieldValue();
    if (f == tree_) return copyNodePath();
    if (auto* tw = qobject_cast<QTreeWidget*>(f)) {
        if (auto* it = tw->currentItem()) {
            QStringList parts;
            for (int c = 0; c < tw->columnCount(); ++c)
                if (!it->text(c).isEmpty()) parts << it->text(c);
            QApplication::clipboard()->setText(parts.join(QLatin1Char('\t')));
        }
        return;
    }
    if (auto* tb = qobject_cast<QTableWidget*>(f)) {
        if (auto* it = tb->currentItem()) QApplication::clipboard()->setText(it->text());
    }
}

void MainWindow::copyNodePath() {
    if (Node* n = currentNode()) {
        const std::string p = n->path();
        QApplication::clipboard()->setText(p.empty() ? QStringLiteral("/") : qs(p));
    }
}

void MainWindow::copyFieldValue() {
    Node* n = currentNode();
    const int row = fields_->currentRow();
    if (!n || row < 0 || row >= static_cast<int>(n->fields.size())) return;
    QApplication::clipboard()->setText(fieldDisplay(n->fields[row]));
}

void MainWindow::copyHex() {
    if (hex_->hasSelection()) QApplication::clipboard()->setText(hex_->selectionHex());
}

void MainWindow::exportReport(bool json) {
    if (!session_) return;
    const QFileInfo fi(currentPath_);
    const QString suggestion = fi.absolutePath() + QLatin1Char('/') + fi.completeBaseName() +
                               (json ? QStringLiteral(".strata.json") : QStringLiteral(".strata.txt"));
    const QString out = QFileDialog::getSaveFileName(this, json ? tr("Export JSON") : tr("Export Text"), suggestion,
                                                     json ? tr("JSON (*.json)") : tr("Text (*.txt)"));
    if (out.isEmpty()) return;
    std::string body;
    try {
        body = json ? toJson(session_->analysis) : toText(session_->analysis);
    } catch (const std::exception& e) {
        QMessageBox::warning(this, tr("Export"), QString::fromUtf8(e.what()));
        return;
    }
    QFile f(out);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
        f.write(body.data(), static_cast<qint64>(body.size())) != static_cast<qint64>(body.size())) {
        QMessageBox::warning(this, tr("Export"), tr("Could not write %1").arg(out));
        return;
    }
    status_->setText(tr("Exported %1").arg(QFileInfo(out).fileName()));
    // The tree may have grown if the exporter expanded lazy nodes.
    tree_->viewport()->update();
}

void MainWindow::addRecent(const QString& path) {
    QSettings st;
    QStringList list = st.value("recentFiles").toStringList();
    list.removeAll(path);
    list.prepend(path);
    while (list.size() > kMaxRecent) list.removeLast();
    st.setValue("recentFiles", list);
    st.setValue("lastDir", QFileInfo(path).absolutePath());
    rebuildRecentMenu();
}

void MainWindow::rebuildRecentMenu() {
    recentMenu_->clear();
    const QStringList list = QSettings().value("recentFiles").toStringList();
    for (int i = 0; i < list.size(); ++i) {
        const QString p = list[i];
        auto* act = recentMenu_->addAction(QStringLiteral("&%1  %2").arg(i + 1 < 10 ? QString::number(i + 1) : QStringLiteral("0"), p));
        connect(act, &QAction::triggered, this, [this, p] { openFile(p); });
    }
    if (!list.isEmpty()) {
        recentMenu_->addSeparator();
        recentMenu_->addAction(tr("Clear"), this, [this] {
            QSettings().remove("recentFiles");
            rebuildRecentMenu();
        });
    }
    recentMenu_->setEnabled(!list.isEmpty());
}

void MainWindow::closeEvent(QCloseEvent* e) {
    QSettings st;
    st.setValue("window/geometry", saveGeometry());
    st.setValue("window/state", saveState());
    st.setValue("window/hsplit", hsplit_->saveState());
    st.setValue("window/vsplit", vsplit_->saveState());
    st.setValue("window/streamsplit", streamSplit_->saveState());
    QMainWindow::closeEvent(e);
}

void MainWindow::dragEnterEvent(QDragEnterEvent* e) {
    if (e->mimeData()->hasUrls()) e->acceptProposedAction();
}

void MainWindow::dropEvent(QDropEvent* e) {
    for (const QUrl& u : e->mimeData()->urls()) {
        if (u.isLocalFile()) {
            openFile(u.toLocalFile());
            e->acceptProposedAction();
            return;
        }
    }
}
