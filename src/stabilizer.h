#pragma once

#include "ink.h"

// Steady strokes: a "pulled string" stabilizer. The ink follows the pen at
// the end of a short string, so hand tremor and digitizer noise shorter than
// the string never reach the stroke. src/web/pad.js repeats it for the
// tablet. Distances are in pixels on a 1080-high screen.
class Stabilizer {
public:
    static constexpr double defaultRadius = 4.0;

    // The pen, nib, marker and highlighter; never shapes, laser or eraser.
    static bool steadies(const QString &tool);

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
