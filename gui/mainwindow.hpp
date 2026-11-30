#pragma once

#include <QFutureWatcher>
#include <QMainWindow>

#include <memory>

#include "strata/pipeline.hpp"

class HexView;
class NodeModel;
class QLabel;
class QMenu;
class QProgressBar;
class QSplitter;
class QTabWidget;
class QTableWidget;
class QTreeView;
class QTreeWidget;
class QTreeWidgetItem;

struct LoadResult {
    std::shared_ptr<strata::Session> session;
    QString error;
};

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    void openFile(const QString& path);
    void openDemo(const QString& path);

protected:
    void closeEvent(QCloseEvent*) override;
    void dragEnterEvent(QDragEnterEvent*) override;
    void dropEvent(QDropEvent*) override;

private:
    void buildUi();
    void buildMenus();
    void startLoad(const QString& path, bool demo);
    void onLoaded();
    void setSession(std::shared_ptr<strata::Session> s, const QString& path);
    void clearViews();
    void populateStreams();
    void populateRoles();
    void populateDiagnostics();
    void showNode(strata::Node* n, bool scrollHex);
    void selectNode(strata::Node* n, bool scrollHex);
    void onTreeSelection();
    void onFieldSelection();
    void onStreamSelection();
    void onDiagnosticActivated(QTreeWidgetItem* item);
    void onHexByte(uint64_t offset);
    void goToOffset();
    void copyContextual();
    void copyNodePath();
    void copyFieldValue();
    void copyHex();
    void exportReport(bool json);
    void addRecent(const QString& path);
    void rebuildRecentMenu();
    void setBusy(bool busy, const QString& what = {});
    strata::Node* currentNode() const;

    std::shared_ptr<strata::Session> session_;
    QString currentPath_;
    QFutureWatcher<LoadResult> watcher_;
    int loadGeneration_ = 0;
    bool selecting_ = false;

    NodeModel* model_ = nullptr;
    QTreeView* tree_ = nullptr;
    QTabWidget* tabs_ = nullptr;
    QTableWidget* fields_ = nullptr;
    QTableWidget* streams_ = nullptr;
    QTreeWidget* streamDetail_ = nullptr;
    QTreeWidget* roles_ = nullptr;
    QTreeWidget* diags_ = nullptr;
    HexView* hex_ = nullptr;
    QSplitter* hsplit_ = nullptr;
    QSplitter* vsplit_ = nullptr;
    QSplitter* streamSplit_ = nullptr;
    QMenu* recentMenu_ = nullptr;
    QMenu* exportMenu_ = nullptr;
    QLabel* status_ = nullptr;
    QLabel* cursorLabel_ = nullptr;
    QProgressBar* busy_ = nullptr;
};
