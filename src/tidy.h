#pragma once

#include "ink.h"

#include <QObject>
#include <QStringList>
#include <QTimer>

// Neat writing: a stabilizer that steadies strokes as they are drawn, and
// Tidy, which straightens a line of handwriting a moment after you pause.
// Tidy keeps every letter as drawn and only moves, scales and slants whole
// words, within small limits, so the writing is still yours.
namespace Tidy {

// Pen, nib and marker, the tools people write with.
bool writes(const QString &tool);
// The tools that are steadied while drawing: the writing tools and the
// highlighter.
bool steadies(const QString &tool);

// Tidied copies of the pending strokes, with the same ids, in the same
// order. Words are leveled onto one baseline, brought to one size and one
// slant, and spaced evenly. `context` is writing already on screen, which a
// continued line lines up with. Drawings, and anything Tidy can't read as a
// line of writing, come back as the same pointers.
QList<StrokePtr> arrange(const QList<StrokePtr> &pending, const QList<StrokePtr> &context, double aspect);

// A "pulled string" stabilizer: the ink follows the pen at the end of a short
// string, so hand tremor and digitizer noise shorter than the string never
// reach the stroke. Distances are in pixels on a 1080-high screen.
class Stabilizer {
public:
    static constexpr double defaultRadius = 4.0;

    explicit Stabilizer(double aspect = 16.0 / 9.0, double radius = defaultRadius)
        : m_aspect(aspect), m_radius(radius) {}
    void start(const InkPoint &point);
    // The points to add for a new pen position; often none.
    QVector<InkPoint> add(const InkPoint &point);
    // Closes the gap to where the pen lifted.
    QVector<InkPoint> finish();

private:
    double distance(const InkPoint &a, const InkPoint &b) const;

    double m_aspect;
    double m_radius;
    InkPoint m_at;
    InkPoint m_pen;
};

} // namespace Tidy

// Runs Tidy on new writing once everyone has paused, while neat writing is on.
class Tidier : public QObject {
    Q_OBJECT

public:
    static constexpr int pauseMs = 1200;

    explicit Tidier(InkModel *model, QObject *parent = nullptr);
    void tidyNow();

private:
    InkModel *m_model;
    QStringList m_pending;
    QTimer m_timer;
};
