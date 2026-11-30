#include <QApplication>
#include <QIcon>
#include <QPalette>
#include <QStringList>
#include <QStyleFactory>

#include "mainwindow.hpp"

namespace {

void applyDarkTheme(QApplication& app) {
    app.setStyle(QStyleFactory::create(QStringLiteral("Fusion")));
    const QColor accent(0xd6, 0x26, 0x2a);
    const QColor window(0x1e, 0x1f, 0x22), base(0x17, 0x18, 0x1a), alt(0x22, 0x23, 0x27);
    const QColor text(0xe2, 0xe2, 0xe5), dim(0x7c, 0x7e, 0x86);
    QPalette p;
    p.setColor(QPalette::Window, window);
    p.setColor(QPalette::WindowText, text);
    p.setColor(QPalette::Base, base);
    p.setColor(QPalette::AlternateBase, alt);
    p.setColor(QPalette::ToolTipBase, alt);
    p.setColor(QPalette::ToolTipText, text);
    p.setColor(QPalette::Text, text);
    p.setColor(QPalette::PlaceholderText, dim);
    p.setColor(QPalette::Button, alt);
    p.setColor(QPalette::ButtonText, text);
    p.setColor(QPalette::BrightText, Qt::white);
    p.setColor(QPalette::Link, accent.lighter(140));
    p.setColor(QPalette::Highlight, accent);
    p.setColor(QPalette::HighlightedText, Qt::white);
    p.setColor(QPalette::Mid, QColor(0x3a, 0x3b, 0x40));
    p.setColor(QPalette::Disabled, QPalette::Text, dim);
    p.setColor(QPalette::Disabled, QPalette::WindowText, dim);
    p.setColor(QPalette::Disabled, QPalette::ButtonText, dim);
    app.setPalette(p);
}

}  // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("Locke Werks"));
    QApplication::setApplicationName(QStringLiteral("Strata"));
    QApplication::setApplicationVersion(QStringLiteral(STRATA_VERSION));
    applyDarkTheme(app);

    QIcon icon(QStringLiteral(":/strata.ico"));
    if (icon.isNull() || icon.availableSizes().isEmpty()) icon = QIcon(QStringLiteral(":/strata.png"));
    QApplication::setWindowIcon(icon);

    MainWindow w;
    w.setWindowIcon(icon);
    w.show();

    // Explorer launches `StrataGui.exe "<path>"`. `--demo <path>` loads the
    // synthetic analysis instead, for testing the views without parsers.
    const QStringList args = app.arguments();
    for (int i = 1; i < args.size(); ++i) {
        if (args[i] == QStringLiteral("--demo") && i + 1 < args.size()) {
            w.openDemo(args[++i]);
            break;
        }
        if (!args[i].startsWith(QStringLiteral("--"))) {
            w.openFile(args[i]);
            break;
        }
    }
    return app.exec();
}
