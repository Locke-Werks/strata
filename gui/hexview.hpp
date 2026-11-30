#pragma once

#include <QAbstractScrollArea>

#include <cstdint>
#include <optional>

#include "strata/bytesource.hpp"

// Hex view over a ByteSource that paints only the rows on screen, so a 100 GB
// file costs the same as a 1 KB one. Positions are 64-bit throughout; only the
// scrollbar is int, and it is scaled when the row count outgrows it.
class HexView : public QAbstractScrollArea {
    Q_OBJECT
public:
    explicit HexView(QWidget* parent = nullptr);

    void setSource(const strata::ByteSource* src);
    void setNodeRange(std::optional<strata::ByteRange> r, uint64_t headerSize);
    void setFieldRange(std::optional<strata::ByteRange> r);
    void scrollToOffset(uint64_t offset);
    void setCursorOffset(uint64_t offset, bool scroll);

    [[nodiscard]] uint64_t cursorOffset() const { return cursor_; }
    [[nodiscard]] bool hasSelection() const { return src_ && selActive_; }
    [[nodiscard]] strata::ByteRange selection() const;
    // Space-separated hex of the selection, capped so a stray select-all on a
    // huge file cannot exhaust memory.
    [[nodiscard]] QString selectionHex(uint64_t cap = 16 * 1024 * 1024) const;

signals:
    // A byte was clicked or the cursor moved onto it by keyboard.
    void byteActivated(uint64_t offset);

protected:
    void paintEvent(QPaintEvent*) override;
    void resizeEvent(QResizeEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseMoveEvent(QMouseEvent*) override;
    void mouseReleaseEvent(QMouseEvent*) override;
    void keyPressEvent(QKeyEvent*) override;
    void wheelEvent(QWheelEvent*) override;
    void scrollContentsBy(int, int) override {}

private:
    static constexpr int kBytesPerRow = 16;
    static constexpr int kScrollMax = 1 << 30;

    [[nodiscard]] uint64_t rowCount() const;
    [[nodiscard]] int visibleRows() const;
    [[nodiscard]] uint64_t maxTop() const;
    [[nodiscard]] std::optional<uint64_t> offsetAt(QPoint p) const;
    void setTop(uint64_t row);
    void syncScrollBar();
    void onScrollValue(int v);
    void updateMetrics();
    void moveCursorBy(int64_t delta, bool extend);

    const strata::ByteSource* src_ = nullptr;
    uint64_t top_ = 0;
    uint64_t cursor_ = 0;
    uint64_t selAnchor_ = 0, selEnd_ = 0;
    bool selActive_ = false;
    bool dragging_ = false;
    bool dragMoved_ = false;
    bool syncing_ = false;
    std::optional<strata::ByteRange> node_;
    uint64_t nodeHeader_ = 0;
    std::optional<strata::ByteRange> field_;

    int charW_ = 8, lineH_ = 16, offDigits_ = 8;
    int hexX_ = 0, asciiX_ = 0;
};
