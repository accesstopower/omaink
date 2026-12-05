#include "stabilizer.h"

#include <cmath>

bool Stabilizer::steadies(const QString &tool) {
    return tool == "pen" || tool == "calligraphy" || tool == "marker" || tool == "highlighter";
}

void Stabilizer::start(const InkPoint &point) { m_at = m_pen = point; }

double Stabilizer::distance(const InkPoint &a, const InkPoint &b) const {
    return std::hypot((a.x - b.x) * m_aspect * 1080, (a.y - b.y) * 1080);
}

QVector<InkPoint> Stabilizer::add(const InkPoint &point) {
    m_pen = point;
    const double d = distance(point, m_at);
    if (d <= m_radius)
        return {};
    const double t = (d - m_radius) / d;
    m_at = {m_at.x + (point.x - m_at.x) * t, m_at.y + (point.y - m_at.y) * t, point.p};
    return {m_at};
}

QVector<InkPoint> Stabilizer::finish() {
    if (distance(m_pen, m_at) < 0.5)
        return {};
    m_at = m_pen;
    return {m_pen};
}
