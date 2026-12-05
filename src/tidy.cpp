#include "tidy.h"

#include <QRectF>
#include <QSet>
#include <algorithm>
#include <cmath>

namespace {

constexpr double referenceHeight = 1080;
constexpr double maxTilt = 12.0 * M_PI / 180.0;    // a line steeper than this is meant
constexpr double maxShear = 0.18;                  // about 10 degrees of slant
constexpr double minScale = 0.8, maxScale = 1.25;  // words keep their size within these

struct Point {
    double x, y;
};

// One stroke while it is being arranged, in pixels on a 1080-high screen.
struct Piece {
    int index;  // into the pending list
    QVector<Point> pts;
    QRectF box;
};

struct Word {
    QList<int> pieces;  // into Line::pieces
    QList<int> marks;   // dots and accents that ride along
    double left = 0, right = 0;
};

double percentile(QVector<double> values, double q) {
    if (values.isEmpty())
        return 0;
    std::sort(values.begin(), values.end());
    const double at = q * (values.size() - 1);
    const int low = int(std::floor(at)), high = int(std::ceil(at));
    return values[low] + (values[high] - values[low]) * (at - low);
}

double median(const QVector<double> &values) { return percentile(values, 0.5); }

QRectF bounds(const QVector<Point> &pts) {
    double x0 = 1e18, y0 = 1e18, x1 = -1e18, y1 = -1e18;
    for (const auto &p : pts) {
        x0 = std::min(x0, p.x), y0 = std::min(y0, p.y);
        x1 = std::max(x1, p.x), y1 = std::max(y1, p.y);
    }
    return QRectF(QPointF(x0, y0), QPointF(x1, y1));
}

// Where the bulk of the writing sits: the line it stands on (most points are
// above it; descenders are the few below) and the height of its body.
struct Metrics {
    double base = 0, top = 0;
    double size() const { return std::max(1.0, base - top); }
};

Metrics metrics(const QList<const QVector<Point> *> &strokes) {
    QVector<double> ys;
    for (const auto *pts : strokes)
        for (const auto &p : *pts)
            ys.append(p.y);
    return {percentile(ys, 0.8), percentile(ys, 0.2)};
}

// The slant of the writing, as horizontal drift per unit of downstroke:
// the mean dx/dy of its near-vertical stretches, weighted by length.
bool slantOf(const QList<const QVector<Point> *> &strokes, double size, double &slant) {
    double sum = 0, weight = 0;
    const double step = 0.15 * size;
    for (const auto *pts : strokes) {
        if (pts->size() < 2)
            continue;
        Point a = pts->first();
        for (const auto &b : *pts) {
            const double dx = b.x - a.x, dy = b.y - a.y, length = std::hypot(dx, dy);
            if (length < step)
                continue;
            if (std::abs(dx) < std::abs(dy) * std::tan(35.0 * M_PI / 180.0)) {
                const double sign = dy > 0 ? 1 : -1;
                sum += (dx * sign) / (dy * sign) * length;
                weight += length;
            }
            a = b;
        }
    }
    if (weight < size)
        return false;
    slant = sum / weight;
    return true;
}

void transform(QVector<Point> &pts, const std::function<Point(Point)> &f) {
    for (auto &p : pts)
        p = f(p);
}

} // namespace

namespace Tidy {

bool writes(const QString &tool) { return tool == "pen" || tool == "calligraphy" || tool == "marker"; }

bool steadies(const QString &tool) { return writes(tool) || tool == "highlighter"; }

QList<StrokePtr> arrange(const QList<StrokePtr> &pending, const QList<StrokePtr> &context, double aspect) {
    const double width = aspect * referenceHeight;
    auto toPixels = [&](const Stroke &stroke) {
        QVector<Point> pts;
        pts.reserve(stroke.pts.size());
        for (const auto &p : stroke.pts)
            pts.append({p.x * width, p.y * referenceHeight});
        return pts;
    };

    QList<Piece> pieces;
    for (int i = 0; i < pending.size(); ++i)
        if (writes(pending[i]->tool) && !pending[i]->pts.isEmpty()) {
            Piece piece{i, toPixels(*pending[i]), {}};
            piece.box = bounds(piece.pts);
            pieces.append(piece);
        }
    QVector<double> heights;
    for (const auto &piece : pieces)
        if (piece.box.height() > 4)
            heights.append(piece.box.height());
    if (heights.isEmpty())
        return pending;
    const double typical = median(heights);

    // Drawings and underlines are left as they are; dots and accents follow
    // the word they belong to; everything else is a letter or a word.
    QList<int> letters, marks;
    for (int i = 0; i < pieces.size(); ++i) {
        const QRectF &box = pieces[i].box;
        if ((box.height() > 3.5 * typical && box.height() > 100) || box.width() > 0.6 * width ||
            (box.width() > 8 * typical && box.height() < 0.35 * typical))
            continue;
        (std::max(box.width(), box.height()) < 0.45 * typical ? marks : letters).append(i);
    }

    // Lines: followed left to right, the way writing goes. A letter joins a
    // line when it covers most of the band of that line's last few letters,
    // so a line that drifts uphill is still one line, and when it isn't far
    // off to the side, so two columns of notes stay apart.
    struct Line {
        QList<int> pieces;
        double top = 0, bottom = 0, left = 0, right = 0;
    };
    QList<Line> lines;
    std::sort(letters.begin(), letters.end(),
              [&](int a, int b) { return pieces[a].box.left() < pieces[b].box.left(); });
    auto bandOf = [&](const QList<int> &members, double &top, double &bottom) {
        QVector<double> tops, bottoms;
        for (int j : members) {
            tops.append(pieces[j].box.top());
            bottoms.append(pieces[j].box.bottom());
        }
        top = median(tops);
        bottom = median(bottoms);
    };
    for (int i : letters) {
        const QRectF &box = pieces[i].box;
        int home = -1;
        double nearest = 1e18;
        for (int l = 0; l < lines.size(); ++l) {
            const Line &line = lines[l];
            double top, bottom;
            bandOf(line.pieces.mid(std::max<qsizetype>(0, line.pieces.size() - 4)), top, bottom);
            const double band = std::max(1.0, bottom - top);
            if (box.left() > line.right + 4 * band)
                continue;
            // Tall letters and descenders reach outside the band, but still
            // cover most of it; the next line down covers none of it.
            const double overlap = std::min(bottom, box.bottom()) - std::max(top, box.top());
            const double share = overlap / std::min(band, std::max(1.0, box.height()));
            if (share < 0.35)
                continue;
            const double off = 1 - share;
            if (off < nearest)
                home = l, nearest = off;
        }
        if (home < 0) {
            lines.append(Line{});
            home = int(lines.size()) - 1;
            lines[home].left = box.left();
            lines[home].right = box.right();
        }
        Line &line = lines[home];
        line.pieces.append(i);
        line.left = std::min(line.left, box.left());
        line.right = std::max(line.right, box.right());
        bandOf(line.pieces, line.top, line.bottom);
    }

    QSet<int> moved;
    for (auto &line : lines) {
        const double band = std::max(1.0, line.bottom - line.top);

        // Words: letters closer than a fraction of the line's height.
        std::sort(line.pieces.begin(), line.pieces.end(),
                  [&](int a, int b) { return pieces[a].box.left() < pieces[b].box.left(); });
        QList<Word> words;
        for (int i : line.pieces) {
            const QRectF &box = pieces[i].box;
            if (words.isEmpty() || box.left() > words.last().right + 0.45 * band)
                words.append({{}, {}, box.left(), box.right()});
            words.last().pieces.append(i);
            words.last().right = std::max(words.last().right, box.right());
        }
        // Dots and accents go with the word right below them.
        for (int i = marks.size() - 1; i >= 0; --i) {
            const QPointF c = pieces[marks[i]].box.center();
            int best = -1;
            double nearest = 0.6 * band;
            for (int w = 0; w < words.size(); ++w) {
                double top, bottom;
                bandOf(words[w].pieces, top, bottom);
                const double wordBand = std::max(1.0, bottom - top);
                if (c.y() < top - 1.2 * wordBand || c.y() > bottom + 0.5 * wordBand)
                    continue;
                const double off = c.x() < words[w].left ? words[w].left - c.x()
                                   : c.x() > words[w].right ? c.x() - words[w].right : 0;
                if (off <= nearest)
                    best = w, nearest = off;
            }
            if (best >= 0) {
                words[best].marks.append(marks[i]);
                marks.removeAt(i);
            }
        }

        auto wordStrokes = [&](const Word &word, bool withMarks) {
            QList<const QVector<Point> *> list;
            for (int i : word.pieces)
                list.append(&pieces[i].pts);
            if (withMarks)
                for (int i : word.marks)
                    list.append(&pieces[i].pts);
            return list;
        };
        auto eachPoint = [&](const Word &word, const std::function<Point(Point)> &f) {
            for (int i : word.pieces)
                transform(pieces[i].pts, f);
            for (int i : word.marks)
                transform(pieces[i].pts, f);
        };

        // Writing already on screen that this line continues sets the target.
        QList<QVector<Point>> nearby;
        for (const auto &stroke : context) {
            if (!writes(stroke->tool) || stroke->pts.isEmpty())
                continue;
            const auto pts = toPixels(*stroke);
            const QRectF box = bounds(pts);
            if (box.height() > 3.5 * typical || std::max(box.width(), box.height()) < 0.45 * typical)
                continue;
            const double y = box.center().y();
            if (y >= line.top - 0.5 * band && y <= line.bottom + 0.5 * band &&
                box.left() < line.right + 6 * band && box.right() > line.left - 6 * band)
                nearby.append(pts);
        }

        // 1. Level the line: the slope of the words' baselines, if there are
        // enough words to tell.
        if (words.size() >= 2) {
            double sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
            for (const auto &word : words) {
                const double w = std::max(1.0, word.right - word.left);
                const double x = (word.left + word.right) / 2, y = metrics(wordStrokes(word, false)).base;
                sw += w, sx += w * x, sy += w * y, sxx += w * x * x, sxy += w * x * y;
            }
            const double denominator = sw * sxx - sx * sx;
            const double tilt = denominator > 1e-9 ? std::atan((sw * sxy - sx * sy) / denominator) : 0;
            if (std::abs(tilt) > 0.5 * M_PI / 180.0 && std::abs(tilt) <= maxTilt) {
                const double px = words.first().left, py = metrics(wordStrokes(words.first(), false)).base;
                const double c = std::cos(-tilt), s = std::sin(-tilt);
                for (const auto &word : words)
                    eachPoint(word, [&](Point p) {
                        const double dx = p.x - px, dy = p.y - py;
                        return Point{px + dx * c - dy * s, py + dx * s + dy * c};
                    });
                for (auto &word : words) {
                    const QRectF box = bounds([&] {
                        QVector<Point> all;
                        for (int i : word.pieces)
                            all += pieces[i].pts;
                        return all;
                    }());
                    word.left = box.left(), word.right = box.right();
                }
            }
        }

        // 2. The size, baseline and slant every word moves toward.
        QVector<double> sizes, bases, slants;
        QList<Metrics> each;
        QList<double> eachSlant;
        QList<bool> hasSlant;
        for (const auto &word : words) {
            const Metrics m = metrics(wordStrokes(word, false));
            each.append(m);
            sizes.append(m.size());
            bases.append(m.base);
            double slant = 0;
            hasSlant.append(slantOf(wordStrokes(word, false), m.size(), slant));
            eachSlant.append(slant);
            if (hasSlant.last())
                slants.append(slant);
        }
        double targetSize = median(sizes), targetBase = median(bases), targetSlant = median(slants);
        bool slantKnown = !slants.isEmpty();
        if (!nearby.isEmpty()) {
            QList<const QVector<Point> *> list;
            for (const auto &pts : nearby)
                list.append(&pts);
            const Metrics m = metrics(list);
            targetSize = m.size();
            targetBase = m.base;
            double slant = 0;
            if (slantOf(list, m.size(), slant))
                targetSlant = slant, slantKnown = true;
        } else if (words.size() < 2) {
            // One word on its own has nothing to line up with.
            continue;
        }

        // 3. Each word: to the common size (around its own baseline start),
        // to the common slant, onto the common baseline.
        for (int w = 0; w < words.size(); ++w) {
            Word &word = words[w];
            const Metrics &m = each[w];
            const double scale = std::clamp(targetSize / m.size(), minScale, maxScale);
            const double shear = slantKnown && hasSlant[w]
                                     ? std::clamp(targetSlant - eachSlant[w], -maxShear, maxShear)
                                     : 0;
            const double lift = std::clamp(targetBase - m.base, -0.6 * targetSize, 0.6 * targetSize);
            const double ax = word.left, ay = m.base;
            eachPoint(word, [&](Point p) {
                double x = ax + (p.x - ax) * scale, y = ay + (p.y - ay) * scale;
                x += shear * (y - ay);
                return Point{x, y + lift};
            });
            double left = 1e18, right = -1e18;
            for (int i : word.pieces)
                for (const auto &p : pieces[i].pts)
                    left = std::min(left, p.x), right = std::max(right, p.x);
            word.left = left, word.right = right;
        }

        // 4. Even out the gaps between words, halfway toward the usual gap,
        // never letting words touch.
        if (words.size() >= 3) {
            QVector<double> gaps;
            for (int w = 1; w < words.size(); ++w)
                gaps.append(words[w].left - words[w - 1].right);
            const double usual = median(gaps);
            double cursor = words.first().right;
            for (int w = 1; w < words.size(); ++w) {
                const double gap = std::max(0.3 * targetSize, 0.5 * gaps[w - 1] + 0.5 * usual);
                const double shift = cursor + gap - words[w].left;
                eachPoint(words[w], [&](Point p) { return Point{p.x + shift, p.y}; });
                words[w].left += shift, words[w].right += shift;
                cursor = words[w].right;
            }
        }

        for (const auto &word : words) {
            for (int i : word.pieces)
                moved.insert(i);
            for (int i : word.marks)
                moved.insert(i);
        }
    }

    QList<StrokePtr> result = pending;
    for (int i : moved) {
        const Piece &piece = pieces[i];
        const Stroke &original = *pending[piece.index];
        double furthest = 0;
        auto copy = StrokePtr::create(original);
        for (int k = 0; k < piece.pts.size(); ++k) {
            const InkPoint &before = original.pts[k];
            InkPoint &after = copy->pts[k];
            after.x = std::clamp(piece.pts[k].x / width, 0.0, 1.0);
            after.y = std::clamp(piece.pts[k].y / referenceHeight, 0.0, 1.0);
            furthest = std::max(furthest, std::hypot((after.x - before.x) * width, (after.y - before.y) * referenceHeight));
        }
        // Moves under a pixel aren't worth redrawing everything for.
        if (furthest >= 0.75)
            result[piece.index] = copy;
    }
    return result;
}

void Stabilizer::start(const InkPoint &point) { m_at = m_pen = point; }

double Stabilizer::distance(const InkPoint &a, const InkPoint &b) const {
    return std::hypot((a.x - b.x) * m_aspect * referenceHeight, (a.y - b.y) * referenceHeight);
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

} // namespace Tidy

Tidier::Tidier(InkModel *model, QObject *parent) : QObject(parent), m_model(model) {
    m_timer.setSingleShot(true);
    connect(m_model, &InkModel::committed, this, [this](const StrokePtr &stroke) {
        if (!m_model->neat() || !Tidy::writes(stroke->tool))
            return;
        m_pending.append(stroke->id);
        m_timer.start(pauseMs);
    });
    connect(m_model, &InkModel::neatChanged, this, [this] {
        if (!m_model->neat()) {
            m_pending.clear();
            m_timer.stop();
        }
    });
    connect(&m_timer, &QTimer::timeout, this, [this] {
        // Someone is still writing; wait for them.
        if (m_model->hasLive())
            m_timer.start(300);
        else
            tidyNow();
    });
}

void Tidier::tidyNow() {
    const QSet<QString> ids(m_pending.begin(), m_pending.end());
    m_pending.clear();
    QList<StrokePtr> pending, context;
    for (const auto &stroke : m_model->strokes())
        (ids.contains(stroke->id) ? pending : context).append(stroke);
    if (!pending.isEmpty())
        m_model->replace(Tidy::arrange(pending, context, m_model->aspect()));
}
