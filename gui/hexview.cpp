#include "hexview.hpp"

#include <QFontDatabase>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollBar>
#include <QWheelEvent>

#include <algorithm>

namespace {
const QColor kAccent(0xd6, 0x26, 0x2a);
const QColor kHeaderTint(0xd6, 0x26, 0x2a, 70);
const QColor kPayloadTint(0x4a, 0x7f, 0xc8, 55);
const QColor kFieldTint(0xf0, 0xa0, 0x30, 170);
}  // namespace

HexView::HexView(QWidget* parent) : QAbstractScrollArea(parent) {
    QFont f = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    f.setStyleHint(QFont::Monospace);
    setFont(f);
    setFocusPolicy(Qt::StrongFocus);
    viewport()->setCursor(Qt::IBeamCursor);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    connect(verticalScrollBar(), &QScrollBar::valueChanged, this, &HexView::onScrollValue);
    updateMetrics();
}

void HexView::setSource(const strata::ByteSource* src) {
    src_ = src;
    top_ = cursor_ = selAnchor_ = selEnd_ = 0;
    selActive_ = false;
    node_.reset();
    field_.reset();
    updateMetrics();
    syncScrollBar();
    viewport()->update();
}

void HexView::setNodeRange(std::optional<strata::ByteRange> r, uint64_t headerSize) {
    node_ = r;
    nodeHeader_ = headerSize;
    viewport()->update();
}

void HexView::setFieldRange(std::optional<strata::ByteRange> r) {
    field_ = r;
    viewport()->update();
}

void HexView::updateMetrics() {
    QFontMetrics fm(font());
    charW_ = std::max(1, fm.horizontalAdvance(QLatin1Char('0')));
    lineH_ = std::max(1, fm.height());
    offDigits_ = 8;
    if (src_) {
        uint64_t s = src_->size();
        int d = 0;
        while (s) { ++d; s >>= 4; }
        offDigits_ = std::max(8, d);
    }
    hexX_ = 6 + (offDigits_ + 2) * charW_;
    asciiX_ = hexX_ + (kBytesPerRow * 3 + 2) * charW_;
    const int total = asciiX_ + (kBytesPerRow + 1) * charW_;
    horizontalScrollBar()->setRange(0, std::max(0, total - viewport()->width()));
    horizontalScrollBar()->setPageStep(viewport()->width());
}

uint64_t HexView::rowCount() const {
    if (!src_) return 0;
    return (src_->size() + kBytesPerRow - 1) / kBytesPerRow;
}

int HexView::visibleRows() const { return std::max(1, viewport()->height() / lineH_); }

uint64_t HexView::maxTop() const {
    const uint64_t rows = rowCount();
    const auto vis = static_cast<uint64_t>(visibleRows());
    return rows > vis ? rows - vis : 0;
}

void HexView::syncScrollBar() {
    syncing_ = true;
    auto* sb = verticalScrollBar();
    const uint64_t mt = maxTop();
    if (mt <= static_cast<uint64_t>(kScrollMax)) {
        sb->setRange(0, static_cast<int>(mt));
        sb->setPageStep(visibleRows());
        sb->setValue(static_cast<int>(top_));
    } else {
        // Scaled: a 100 GB file has ~6.7e9 rows, far past INT_MAX.
        sb->setRange(0, kScrollMax);
        sb->setPageStep(std::max(1, static_cast<int>(static_cast<double>(visibleRows()) * kScrollMax / mt)));
        sb->setValue(static_cast<int>(static_cast<double>(top_) / mt * kScrollMax));
    }
    syncing_ = false;
}

void HexView::onScrollValue(int v) {
    if (syncing_) return;
    const uint64_t mt = maxTop();
    if (mt <= static_cast<uint64_t>(kScrollMax))
        top_ = static_cast<uint64_t>(v);
    else
        top_ = std::min<uint64_t>(mt, static_cast<uint64_t>(static_cast<double>(v) / kScrollMax * mt));
    viewport()->update();
}

void HexView::setTop(uint64_t row) {
    top_ = std::min(row, maxTop());
    syncScrollBar();
    viewport()->update();
}

void HexView::scrollToOffset(uint64_t offset) {
    const uint64_t row = offset / kBytesPerRow;
    const auto vis = static_cast<uint64_t>(visibleRows());
    if (row >= top_ && row < top_ + vis) return;
    setTop(row > vis / 4 ? row - vis / 4 : 0);
}

void HexView::setCursorOffset(uint64_t offset, bool scroll) {
    if (!src_ || src_->size() == 0) return;
    cursor_ = std::min(offset, src_->size() - 1);
    if (scroll) scrollToOffset(cursor_);
    viewport()->update();
}

strata::ByteRange HexView::selection() const {
    const uint64_t a = std::min(selAnchor_, selEnd_), b = std::max(selAnchor_, selEnd_);
    return {a, b - a + 1};
}

QString HexView::selectionHex(uint64_t cap) const {
    if (!hasSelection()) return {};
    auto r = selection();
    r.size = std::min(r.size, cap);
    auto bytes = src_->view(r);
    QString out;
    out.reserve(static_cast<qsizetype>(bytes.size() * 3));
    static const char* digits = "0123456789ABCDEF";
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (i) out += (i % kBytesPerRow == 0) ? QLatin1Char('\n') : QLatin1Char(' ');
        out += QLatin1Char(digits[bytes[i] >> 4]);
        out += QLatin1Char(digits[bytes[i] & 15]);
    }
    return out;
}

std::optional<uint64_t> HexView::offsetAt(QPoint p) const {
    if (!src_) return std::nullopt;
    const int x = p.x() + horizontalScrollBar()->value();
    const uint64_t row = top_ + static_cast<uint64_t>(std::max(0, p.y()) / lineH_);
    int col = -1;
    if (x >= hexX_ && x < asciiX_ - charW_) {
        int c = (x - hexX_) / charW_;
        if (c >= 8 * 3 + 1) c -= 1;  // gap after the eighth byte
        col = std::clamp(c / 3, 0, kBytesPerRow - 1);
    } else if (x >= asciiX_) {
        col = std::clamp((x - asciiX_) / charW_, 0, kBytesPerRow - 1);
    } else {
        col = 0;
    }
    const uint64_t off = row * kBytesPerRow + static_cast<uint64_t>(col);
    if (src_->size() == 0) return std::nullopt;
    return std::min(off, src_->size() - 1);
}

void HexView::paintEvent(QPaintEvent*) {
    QPainter p(viewport());
    const QPalette pal = palette();
    p.fillRect(viewport()->rect(), pal.base());
    if (!src_) {
        p.setPen(pal.color(QPalette::PlaceholderText));
        p.drawText(viewport()->rect(), Qt::AlignCenter, tr("Open a file to see its bytes"));
        return;
    }
    p.setFont(font());
    p.translate(-horizontalScrollBar()->value(), 0);
    const QFontMetrics fm(font());
    const int ascent = fm.ascent();
    const QColor offColor = pal.color(QPalette::PlaceholderText);
    const QColor textColor = pal.color(QPalette::Text);
    const QColor dimColor = pal.color(QPalette::Disabled, QPalette::Text);
    const QColor selColor = pal.color(QPalette::Highlight);
    const bool sel = selActive_;
    const auto selR = selection();
    static const char* digits = "0123456789ABCDEF";

    // Separator between offset column and hex.
    p.fillRect(QRect(hexX_ - charW_, 0, 1, viewport()->height()), pal.color(QPalette::Mid));

    const int rows = visibleRows() + 1;
    for (int r = 0; r < rows; ++r) {
        const uint64_t row = top_ + static_cast<uint64_t>(r);
        if (row >= rowCount()) break;
        const uint64_t rowOff = row * kBytesPerRow;
        const int y = r * lineH_;
        const auto bytes = src_->view(rowOff, kBytesPerRow);

        p.setPen(offColor);
        p.drawText(6, y + ascent,
                   QString::number(rowOff, 16).toUpper().rightJustified(offDigits_, QLatin1Char('0')));

        for (int i = 0; i < static_cast<int>(bytes.size()); ++i) {
            const uint64_t off = rowOff + static_cast<uint64_t>(i);
            const int hx = hexX_ + (i * 3 + (i >= 8 ? 1 : 0)) * charW_;
            const int ax = asciiX_ + i * charW_;

            QColor bg;
            if (sel && selR.contains(off)) bg = selColor;
            else if (field_ && field_->contains(off)) bg = kFieldTint;
            else if (node_ && node_->contains(off))
                bg = off < node_->offset + nodeHeader_ ? kHeaderTint : kPayloadTint;
            if (bg.isValid()) {
                // Extend the hex cell over the trailing space when the next
                // byte shares the tint, so ranges read as one band.
                const bool joinNext = i + 1 < kBytesPerRow && i != 7 &&
                                      ((sel && selR.contains(off + 1)) ||
                                       (field_ && field_->contains(off + 1)) ||
                                       (node_ && node_->contains(off + 1)));
                p.fillRect(QRect(hx, y, charW_ * (joinNext ? 3 : 2), lineH_), bg);
                p.fillRect(QRect(ax, y, charW_, lineH_), bg);
            }
            const uint8_t b = bytes[i];
            p.setPen(b == 0 ? dimColor : textColor);
            const QChar hex[2] = {QLatin1Char(digits[b >> 4]), QLatin1Char(digits[b & 15])};
            p.drawText(hx, y + ascent, QString(hex, 2));
            const QChar ch = (b >= 0x20 && b < 0x7f) ? QLatin1Char(static_cast<char>(b)) : QLatin1Char('.');
            p.setPen(b >= 0x20 && b < 0x7f ? textColor : dimColor);
            p.drawText(ax, y + ascent, QString(ch));

            if (off == cursor_) {
                p.setPen(QPen(kAccent, 1));
                p.setBrush(Qt::NoBrush);
                p.drawRect(QRect(hx - 1, y, charW_ * 2 + 1, lineH_ - 1));
                p.drawRect(QRect(ax, y, charW_ - 1, lineH_ - 1));
            }
        }
    }
}

void HexView::resizeEvent(QResizeEvent* e) {
    QAbstractScrollArea::resizeEvent(e);
    updateMetrics();
    top_ = std::min(top_, maxTop());
    syncScrollBar();
}

void HexView::mousePressEvent(QMouseEvent* e) {
    if (e->button() != Qt::LeftButton) return QAbstractScrollArea::mousePressEvent(e);
    auto off = offsetAt(e->position().toPoint());
    if (!off) return;
    if (e->modifiers() & Qt::ShiftModifier) {
        if (!selActive_) selAnchor_ = cursor_;
        selEnd_ = *off;
        selActive_ = true;
    } else {
        selAnchor_ = selEnd_ = *off;
        selActive_ = false;
    }
    cursor_ = *off;
    dragging_ = true;
    dragMoved_ = false;
    viewport()->update();
}

void HexView::mouseMoveEvent(QMouseEvent* e) {
    if (!dragging_) return;
    auto off = offsetAt(e->position().toPoint());
    if (!off) return;
    if (*off != selAnchor_) {
        dragMoved_ = true;
        selActive_ = true;
    }
    selEnd_ = cursor_ = *off;
    // Drag past the edges scrolls.
    if (e->position().y() < 0 && top_ > 0) setTop(top_ - 1);
    else if (e->position().y() > viewport()->height()) setTop(top_ + 1);
    viewport()->update();
}

void HexView::mouseReleaseEvent(QMouseEvent* e) {
    if (e->button() != Qt::LeftButton || !dragging_) return;
    dragging_ = false;
    if (!dragMoved_) emit byteActivated(cursor_);
}

void HexView::moveCursorBy(int64_t delta, bool extend) {
    if (!src_ || src_->size() == 0) return;
    const uint64_t last = src_->size() - 1;
    uint64_t next = cursor_;
    if (delta < 0) next = static_cast<uint64_t>(-delta) > cursor_ ? 0 : cursor_ - static_cast<uint64_t>(-delta);
    else next = std::min(last, cursor_ + static_cast<uint64_t>(delta));
    if (extend) {
        if (!selActive_) selAnchor_ = cursor_;
        selActive_ = true;
        selEnd_ = next;
    } else {
        selActive_ = false;
    }
    cursor_ = next;
    scrollToOffset(cursor_);
    viewport()->update();
    if (!extend) emit byteActivated(cursor_);
}

void HexView::keyPressEvent(QKeyEvent* e) {
    const bool shift = e->modifiers() & Qt::ShiftModifier;
    const int64_t page = static_cast<int64_t>(visibleRows()) * kBytesPerRow;
    switch (e->key()) {
        case Qt::Key_Left: moveCursorBy(-1, shift); return;
        case Qt::Key_Right: moveCursorBy(1, shift); return;
        case Qt::Key_Up: moveCursorBy(-kBytesPerRow, shift); return;
        case Qt::Key_Down: moveCursorBy(kBytesPerRow, shift); return;
        case Qt::Key_PageUp: moveCursorBy(-page, shift); return;
        case Qt::Key_PageDown: moveCursorBy(page, shift); return;
        case Qt::Key_Home:
            if (e->modifiers() & Qt::ControlModifier) moveCursorBy(-static_cast<int64_t>(cursor_), shift);
            else moveCursorBy(-static_cast<int64_t>(cursor_ % kBytesPerRow), shift);
            return;
        case Qt::Key_End:
            if (src_ && (e->modifiers() & Qt::ControlModifier))
                moveCursorBy(static_cast<int64_t>(src_->size() - 1 - cursor_), shift);
            else
                moveCursorBy(kBytesPerRow - 1 - static_cast<int64_t>(cursor_ % kBytesPerRow), shift);
            return;
        case Qt::Key_Return:
        case Qt::Key_Enter: emit byteActivated(cursor_); return;
        default: break;
    }
    QAbstractScrollArea::keyPressEvent(e);
}

void HexView::wheelEvent(QWheelEvent* e) {
    // Handled in rows rather than through the scrollbar, whose steps are
    // coarse once it is scaled for a huge file.
    const int steps = e->angleDelta().y() / 40;  // three rows per notch
    if (steps == 0) {
        const int px = e->pixelDelta().y();
        if (px == 0) return;
        const int rows = -px / lineH_;
        if (rows < 0) setTop(top_ > static_cast<uint64_t>(-rows) ? top_ + rows : 0);
        else setTop(top_ + static_cast<uint64_t>(rows));
        return;
    }
    if (steps > 0) setTop(top_ > static_cast<uint64_t>(steps) ? top_ - static_cast<uint64_t>(steps) : 0);
    else setTop(top_ + static_cast<uint64_t>(-steps));
    e->accept();
}
