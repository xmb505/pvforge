#include "anim/Anim.h"
#include "model/Model.h"

#include <QCoreApplication>
#include <QHash>
#include <QPainterPath>
#include <QRectF>
#include <QSet>
#include <QTextStream>
#include <QTransform>
#include <QtMath>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <utility>

using namespace pvf;
using namespace pvf::model;

namespace {

int gChecks = 0;
int gFailures = 0;

void check(bool condition, const char* expression, const QString& detail,
           const char* file, int line)
{
    ++gChecks;
    if (condition)
        return;

    ++gFailures;
    QTextStream(stderr) << QStringLiteral("FAIL %1:%2  %3  %4")
                                  .arg(QString::fromLatin1(file))
                                  .arg(line)
                                  .arg(QString::fromLatin1(expression), detail)
                        << '\n';
}

bool nearly(double a, double b, double epsilon)
{
    return std::abs(a - b) <= epsilon;
}

void checkNear(double actual, double expected, double epsilon,
               const char* expression, const char* file, int line)
{
    check(nearly(actual, expected, epsilon), expression,
          QStringLiteral("(got %1, expected %2, eps %3)")
              .arg(actual)
              .arg(expected)
              .arg(epsilon),
          file, line);
}

bool transformNear(const QTransform& a, const QTransform& b, double epsilon)
{
    return nearly(a.m11(), b.m11(), epsilon)
           && nearly(a.m12(), b.m12(), epsilon)
           && nearly(a.m21(), b.m21(), epsilon)
           && nearly(a.m22(), b.m22(), epsilon)
           && nearly(a.dx(), b.dx(), epsilon)
           && nearly(a.dy(), b.dy(), epsilon);
}

#define CHECK(condition) check((condition), #condition, QString(), __FILE__, __LINE__)
#define CHECK_NEAR(actual, expected, epsilon) \
    checkNear((actual), (expected), (epsilon), #actual " ~= " #expected, __FILE__, __LINE__)

Entity makeEntity(const Uuid& uuid, int start = 0, int end = 100)
{
    Entity entity;
    entity.uuid = uuid;
    entity.name = uuid;
    entity.start = start;
    entity.end = end;
    return entity;
}

// Test helper: writes one animation parameter as a piecewise-linear track.
// Whole-frame keyframes are created at the union of the existing frames and the
// new breakpoints, so every other parameter keeps the value it already had at
// that frame.  This mirrors the old per-property track setup used by the tests.
void setTrack(Entity& entity, const char* name,
              std::initializer_list<std::pair<int, double>> keys)
{
    const QString property = QString::fromLatin1(name);
    QVector<std::pair<int, double>> points(keys.begin(), keys.end());
    std::sort(points.begin(), points.end());

    const auto valueAt = [&points](double frame) -> double {
        if (points.isEmpty())
            return 0.0;
        if (frame <= points.first().first)
            return points.first().second;
        if (frame >= points.last().first)
            return points.last().second;
        for (int i = 1; i < points.size(); ++i)
        {
            if (frame <= points.at(i).first)
            {
                const auto& left = points.at(i - 1);
                const auto& right = points.at(i);
                const double span = right.first - left.first;
                if (span <= 0)
                    return right.second;
                const double t = (frame - left.first) / span;
                return left.second + (right.second - left.second) * t;
            }
        }
        return points.last().second;
    };

    QSet<int> frames;
    for (const Keyframe& key : entity.keyframes)
        frames.insert(key.frame);
    for (const auto& point : points)
        frames.insert(point.first);

    QVector<Keyframe> merged;
    merged.reserve(frames.size());
    for (const int frame : frames)
    {
        const KeyframeSample sample =
            model::entitySampleAt(entity, double(frame));
        Keyframe key;
        key.frame = frame;
        key.x = sample.x;
        key.y = sample.y;
        key.rotation = sample.rotation;
        key.scaleX = sample.scaleX;
        key.scaleY = sample.scaleY;
        key.opacity = sample.opacity;
        key.visible = sample.visible;
        key.physicsInteract = sample.physicsInteract;
        key.content = sample.content;
        key.htmlVars = sample.htmlVars;
        if (const Keyframe* existing = model::keyframeAt(entity.keyframes, frame))
        {
            key.easing = existing->easing;
            key.note = existing->note;
            key.extras = existing->extras;
        }

        const double value = valueAt(frame);
        if (property == QLatin1String("x"))
            key.x = value;
        else if (property == QLatin1String("y"))
            key.y = value;
        else if (property == QLatin1String("rotation"))
            key.rotation = value;
        else if (property == QLatin1String("scaleX"))
            key.scaleX = value;
        else if (property == QLatin1String("scaleY"))
            key.scaleY = value;
        else if (property == QLatin1String("opacity"))
            key.opacity = value;
        else if (property == QLatin1String("visible"))
            key.visible = value != 0.0;
        else if (property == QLatin1String("physicsInteract"))
            key.physicsInteract = value != 0.0;
        merged.append(key);
    }

    model::sortKeyframes(merged);
    entity.keyframes = merged;
}

SolverSegment makeSegment(const Uuid& id, SolverEffect effect, int startFrame,
                          int endFrame, const Uuid& target = Uuid())
{
    SolverSegment segment;
    segment.id = id;
    segment.effect = effect;
    segment.startFrame = startFrame;
    segment.endFrame = endFrame;
    if (!target.isEmpty())
        segment.params.insert(QStringLiteral("targetUuid"), target);
    return segment;
}

void addEntity(Project& project, const Entity& entity)
{
    project.entities.insert(entity.uuid, entity);
}

class MockWorld final : public anim::World
{
public:
    QHash<Uuid, solver::Pose> poses;
    QHash<Uuid, QPainterPath> shapes;
    QSet<Uuid> interactive;
    QVector<Uuid> bodies;
    mutable QSet<int> queriedFrames;
    mutable int poseQueries = 0;

    solver::Pose poseOf(const Uuid& uuid, int projectFrame) const override
    {
        ++poseQueries;
        queriedFrames.insert(projectFrame);
        return poses.value(uuid);
    }

    QPainterPath shapeOf(const Uuid& uuid, int projectFrame) const override
    {
        Q_UNUSED(projectFrame);
        return shapes.value(uuid);
    }

    bool physicsInteract(const Uuid& uuid, int projectFrame) const override
    {
        Q_UNUSED(projectFrame);
        return interactive.contains(uuid);
    }

    QVector<Uuid> physicsEntities(int projectFrame) const override
    {
        Q_UNUSED(projectFrame);
        return bodies;
    }
};

void testNormalTracks()
{
    Project project;
    Entity entity = makeEntity(QStringLiteral("normal"));
    setTrack(entity, "x", {{0, 0.0}, {10, 100.0}});
    setTrack(entity, "y", {{0, 0.0}, {20, 50.0}});
    setTrack(entity, "rotation", {{0, 0.0}, {10, 90.0}});
    setTrack(entity, "opacity", {{0, 1.0}, {10, 0.5}});
    addEntity(project, entity);

    Entity staticEntity = makeEntity(QStringLiteral("static"));
    staticEntity.transform.x = 7.0;
    staticEntity.transform.y = 9.0;
    staticEntity.transform.opacity = 0.4;
    addEntity(project, staticEntity);

    MockWorld world;
    const anim::Pose pose = anim::evaluateEntity(project, QStringLiteral("normal"), 5, world);
    const QPointF origin = pose.world.map(QPointF(0.0, 0.0));
    CHECK_NEAR(origin.x(), 50.0, 1e-6);
    CHECK_NEAR(origin.y(), 12.5, 1e-6);
    CHECK_NEAR(pose.opacity, 0.75, 1e-9);
    CHECK(pose.visible);

    const QPointF xUnit = pose.world.map(QPointF(1.0, 0.0));
    CHECK_NEAR(xUnit.x() - origin.x(), std::cos(M_PI / 4.0), 1e-9);
    CHECK_NEAR(xUnit.y() - origin.y(), std::sin(M_PI / 4.0), 1e-9);

    const anim::Pose staticPose = anim::evaluateEntity(
        project, QStringLiteral("static"), 42, world);
    const QPointF staticOrigin = staticPose.world.map(QPointF(0.0, 0.0));
    CHECK_NEAR(staticOrigin.x(), 7.0, 1e-9);
    CHECK_NEAR(staticOrigin.y(), 9.0, 1e-9);
    CHECK_NEAR(staticPose.opacity, 0.4, 1e-9);
}

void testPivotFormula()
{
    Project project;
    Entity entity = makeEntity(QStringLiteral("pivot"));
    entity.transform.x = 10.0;
    entity.transform.y = 20.0;
    entity.transform.rotation = 90.0;
    entity.transform.scaleX = 2.0;
    entity.transform.scaleY = 3.0;
    entity.transform.pivotX = 5.0;
    entity.transform.pivotY = 0.0;
    addEntity(project, entity);

    MockWorld world;
    const anim::Pose pose = anim::evaluateEntity(project, entity.uuid, 0, world);
    const QPointF pivotPoint = pose.world.map(QPointF(5.0, 0.0));
    const QPointF offsetPoint = pose.world.map(QPointF(6.0, 0.0));
    CHECK_NEAR(pivotPoint.x(), 15.0, 1e-9);
    CHECK_NEAR(pivotPoint.y(), 20.0, 1e-9);
    CHECK_NEAR(offsetPoint.x(), 15.0, 1e-9);
    CHECK_NEAR(offsetPoint.y(), 22.0, 1e-9);
}

void testGravitySegment()
{
    Project project;
    Entity entity = makeEntity(QStringLiteral("falling"), 0, 100);
    setTrack(entity, "x", {{0, 0.0}});
    setTrack(entity, "y", {{0, 0.0}});

    SolverSegment segment = makeSegment(
        QStringLiteral("seg-gravity"), SolverEffect::Gravity, 0, 10,
        QStringLiteral("ground"));
    // Model space is Y-up: down is -Y, both for the initial velocity and for
    // the 980 px/s^2 gravity acceleration.
    segment.initialVelocity = QPointF(0.0, -30.0);
    entity.solvers.append(segment);
    addEntity(project, entity);
    addEntity(project, makeEntity(QStringLiteral("ground")));

    MockWorld world;
    world.poses.insert(QStringLiteral("ground"),
                       solver::Pose{QPointF(0.0, -500.0), 0.0});

    const QPointF frame1 = anim::evaluateEntity(project, entity.uuid, 1, world)
                               .world.map(QPointF(0.0, 0.0));
    const double expected = -30.0 / 30.0 - 0.5 * 980.0 / (30.0 * 30.0);
    CHECK_NEAR(frame1.x(), 0.0, 1e-9);
    CHECK_NEAR(frame1.y(), expected, 1e-9);
}

// Issue #52: the black hole only resizes the entity when the user opts in.
void testBlackHoleCaptureScale()
{
    Project project;
    Entity entity = makeEntity(QStringLiteral("ball"), 0, 120);
    entity.transform.x = 150.0;
    entity.transform.y = 0.0;
    entity.transform.scaleX = 2.0;
    entity.transform.scaleY = 2.0;
    setTrack(entity, "x", {{0, 150.0}});
    setTrack(entity, "y", {{0, 0.0}});

    SolverSegment segment = makeSegment(
        QStringLiteral("seg-hole"), SolverEffect::BlackHole, 0, -1,
        QStringLiteral("hole"));
    segment.params.insert(QStringLiteral("mass"), 5000.0);
    segment.params.insert(QStringLiteral("eventHorizonRadius"), 20.0);
    segment.params.insert(QStringLiteral("objectRadius"), 5.0);
    segment.params.insert(QStringLiteral("softening"), 20.0);
    entity.solvers.append(segment);
    addEntity(project, entity);
    addEntity(project, makeEntity(QStringLiteral("hole")));

    MockWorld world;
    world.poses.insert(QStringLiteral("hole"),
                       solver::Pose{QPointF(0.0, 0.0), 0.0});

    const auto scaleAt = [&](int frame) {
        return anim::evaluateEntity(project, entity.uuid, frame, world)
            .world.m11();
    };

    // Default: the entity stops at the capture point with its own size.
    CHECK_NEAR(scaleAt(1), 2.0, 1e-9);
    CHECK_NEAR(scaleAt(119), 2.0, 1e-9);

    // Opt-in: the same entity shrinks to zero and stays swallowed.
    entity.solvers[0].params.insert(QStringLiteral("captureShrink"), true);
    project.entities[entity.uuid] = entity;
    CHECK_NEAR(scaleAt(0), 2.0, 1e-6);
    double smallest = 2.0;
    for (int frame = 0; frame < 120; ++frame)
        smallest = std::min(smallest, scaleAt(frame));
    CHECK(smallest < 2.0);
    CHECK_NEAR(scaleAt(119), 0.0, 1e-9);
}

void testSpinSegment()
{    Project project;
    Entity entity = makeEntity(QStringLiteral("spin"), 0, 100);
    setTrack(entity, "rotation", {{0, 10.0}, {20, 100.0}});
    SolverSegment segment = makeSegment(
        QStringLiteral("seg-spin"), SolverEffect::Spin, 0, 10);
    segment.params.insert(QStringLiteral("angularVelocity"), 6.0);
    segment.params.insert(QStringLiteral("direction"), 1);
    entity.solvers.append(segment);
    addEntity(project, entity);

    MockWorld world;
    const auto rotationAt = [&](int frame)
    {
        const anim::Pose pose = anim::evaluateEntity(project, entity.uuid, frame, world);
        return qRadiansToDegrees(std::atan2(pose.world.m12(), pose.world.m11()));
    };

    // direction +1 is clockwise, i.e. decreasing rotation in Y-up space.
    CHECK_NEAR(rotationAt(5), -20.0, 1e-6);
    CHECK_NEAR(rotationAt(15), 25.0, 1e-6);
    CHECK_NEAR(rotationAt(20), 100.0, 1e-6);
}

void testOrbitSegmentMiddle()
{
    Project project;
    Entity entity = makeEntity(QStringLiteral("orbit"), 10, 110);
    entity.transform.opacity = 0.9;
    setTrack(entity, "x", {{10, 600.0}});
    setTrack(entity, "y", {{10, 500.0}});

    SolverSegment segment = makeSegment(
        QStringLiteral("seg-orbit"), SolverEffect::Orbit, 10, 40,
        QStringLiteral("target"));
    segment.params.insert(QStringLiteral("periodFrames"), 60.0);
    segment.params.insert(QStringLiteral("aspect"), 1.0);
    segment.params.insert(QStringLiteral("angle"), 0.0);
    segment.params.insert(QStringLiteral("direction"), 1);
    entity.solvers.append(segment);
    addEntity(project, entity);

    Entity target = makeEntity(QStringLiteral("target"));
    target.transform.x = 500.0;
    target.transform.y = 500.0;
    addEntity(project, target);

    MockWorld world;
    world.poses.insert(QStringLiteral("target"),
                       solver::Pose{QPointF(500.0, 500.0), 0.0});

    const model::SolverSegment* active = anim::solverAt(entity, 10);
    CHECK(active != nullptr && active->id == QStringLiteral("seg-orbit"));
    CHECK(anim::solverAt(entity, 40) == active);
    CHECK(anim::solverAt(entity, 41) == nullptr);
    CHECK(anim::solverAt(entity, 9) == nullptr);

    const anim::Pose start = anim::evaluateEntity(
        project, QStringLiteral("orbit"), 20, world);
    const QPointF startOrigin = start.world.map(QPointF(0.0, 0.0));
    CHECK_NEAR(startOrigin.x(), 600.0, 1e-6);
    CHECK_NEAR(startOrigin.y(), 500.0, 1e-6);
    CHECK_NEAR(start.opacity, 0.9, 1e-9);

    const anim::Pose pose = anim::evaluateEntity(
        project, QStringLiteral("orbit"), 25, world);
    const QPointF origin = pose.world.map(QPointF(0.0, 0.0));
    // direction +1 is clockwise: five frames of a 60-frame period move the
    // planet 30 degrees below its +X start point in Y-up space.
    const double expectedX = 500.0 + 100.0 * std::cos(-M_PI / 6.0);
    const double expectedY = 500.0 + 100.0 * std::sin(-M_PI / 6.0);
    CHECK_NEAR(origin.x(), expectedX, 1e-6);
    CHECK_NEAR(origin.y(), expectedY, 1e-6);
    CHECK(world.queriedFrames.contains(25));
}

void testSegmentEndContinuity()
{
    Project project;
    Entity entity = makeEntity(QStringLiteral("continuity"), 0, 200);
    setTrack(entity, "x", {{0, 100.0}, {60, 200.0}});

    SolverSegment segment = makeSegment(
        QStringLiteral("seg-continuity"), SolverEffect::Orbit, 0, 30,
        QStringLiteral("origin"));
    segment.params.insert(QStringLiteral("periodFrames"), 60.0);
    entity.solvers.append(segment);
    addEntity(project, entity);

    addEntity(project, makeEntity(QStringLiteral("origin")));

    MockWorld world;
    world.poses.insert(QStringLiteral("origin"),
                       solver::Pose{QPointF(0.0, 0.0), 0.0});

    const double x30 = anim::evaluateEntity(project, QStringLiteral("continuity"), 30, world)
                           .world.map(QPointF(0.0, 0.0)).x();
    const double x31 = anim::evaluateEntity(project, QStringLiteral("continuity"), 31, world)
                           .world.map(QPointF(0.0, 0.0)).x();
    const double x45 = anim::evaluateEntity(project, QStringLiteral("continuity"), 45, world)
                           .world.map(QPointF(0.0, 0.0)).x();
    const double x60 = anim::evaluateEntity(project, QStringLiteral("continuity"), 60, world)
                           .world.map(QPointF(0.0, 0.0)).x();
    const double y31 = anim::evaluateEntity(project, QStringLiteral("continuity"), 31, world)
                           .world.map(QPointF(0.0, 0.0)).y();

    CHECK_NEAR(x30, -100.0, 1e-6);
    CHECK_NEAR(x31, -90.0, 1e-6);
    CHECK_NEAR(x45, 50.0, 1e-6);
    CHECK_NEAR(x60, 200.0, 1e-6);
    CHECK_NEAR(y31, 0.0, 1e-6);
    CHECK_NEAR(x31 - x30, 10.0, 1e-6);
    CHECK(anim::solverAt(entity, 31) == nullptr);
}

void testAutomaticStopAnchorsNextKey()
{
    Project project;
    Entity entity = makeEntity(QStringLiteral("auto-stop"), 0, 100);
    setTrack(entity, "x", {{0, 0.0}});
    // The ordinary key after the physical stop starts from the solved stop
    // pose, not from the clip end.
    setTrack(entity, "y", {{0, 0.0}, {80, 200.0}});

    SolverSegment segment = makeSegment(
        QStringLiteral("seg-auto-stop"), SolverEffect::Gravity, 0, -1,
        QStringLiteral("ground"));
    segment.params.insert(QStringLiteral("strength"), 500.0);
    segment.params.insert(QStringLiteral("elasticity"), 0.0);
    segment.params.insert(QStringLiteral("friction"), 0.5);
    segment.params.insert(QStringLiteral("stopThreshold"), 10.0);
    entity.solvers.append(segment);
    addEntity(project, entity);
    addEntity(project, makeEntity(QStringLiteral("ground")));

    MockWorld world;
    QPainterPath ball;
    ball.addRect(QRectF(-10.0, -10.0, 20.0, 20.0));
    world.shapes.insert(QStringLiteral("auto-stop"), ball);
    world.poses.insert(QStringLiteral("auto-stop"),
                       solver::Pose{QPointF(0.0, 0.0), 0.0});
    QPainterPath ground;
    ground.addRect(QRectF(-500.0, -300.0, 1000.0, 200.0));
    world.shapes.insert(QStringLiteral("ground"), ground);
    world.poses.insert(QStringLiteral("ground"),
                       solver::Pose{QPointF(0.0, 0.0), 0.0});
    world.interactive.insert(QStringLiteral("ground"));

    const auto yAt = [&](double frame)
    {
        return anim::evaluateEntity(project, entity.uuid, frame, world)
            .world.map(QPointF(0.0, 0.0))
            .y();
    };

    // Y decreases while the ball falls, then the anchored interpolation to
    // the key at frame 80 makes it rise again.  The first significant rise
    // marks the frame after the physical stop (collision resolution can move
    // the resting pose by a hundredth of a pixel).
    int stopFrame = -1;
    double stopY = yAt(0);
    for (int frame = 1; frame < 79; ++frame)
    {
        const double y = yAt(frame);
        if (y > stopY + 1.0)
        {
            stopFrame = frame - 1;
            stopY = yAt(stopFrame);
            break;
        }
        stopY = y;
    }
    CHECK(stopFrame > 0);
    CHECK(stopFrame < 70);
    CHECK_NEAR(stopY, -90.0, 0.5);
    if (stopFrame <= 0 || stopFrame >= 70)
        return;

    // The segment is over at the stop frame: the solved pose is the implicit
    // left key for the next ordinary key at frame 80.  Anchoring at the clip
    // end instead would keep y at the resting value until frame 80.
    const double anchored = stopY + (200.0 - stopY)
            * double(10) / double(80 - stopFrame);
    CHECK_NEAR(yAt(stopFrame + 10), anchored, 1e-6);
    CHECK(yAt(stopFrame + 10) > stopY + 20.0);
    CHECK_NEAR(yAt(80), 200.0, 1e-6);
}

void testFractionalTracks()
{
    Project project;
    Entity entity = makeEntity(QStringLiteral("fractional"));
    setTrack(entity, "x", {{0, 0.0}, {10, 10.0}});
    addEntity(project, entity);

    Entity stepEntity = makeEntity(QStringLiteral("fractional-visible"));
    setTrack(stepEntity, "visible", {{0, 1.0}, {10, 0.0}});
    addEntity(project, stepEntity);

    MockWorld world;
    const QPointF mid = anim::evaluateEntity(project, entity.uuid, 5.5, world)
                            .world.map(QPointF(0.0, 0.0));
    CHECK_NEAR(mid.x(), 5.5, 1e-9);

    const QPointF quarter =
        anim::evaluateEntity(project, entity.uuid, 2.25, world)
            .world.map(QPointF(0.0, 0.0));
    CHECK_NEAR(quarter.x(), 2.25, 1e-9);

    // Step tracks only change on integer frames.
    CHECK(anim::evaluateEntity(project, stepEntity.uuid, 9.9, world).visible);
    CHECK(!anim::evaluateEntity(project, stepEntity.uuid, 10.0, world).visible);
}

void testFractionalSolverSegment()
{
    Project project;
    Entity entity = makeEntity(QStringLiteral("fractional-spin"), 0, 100);
    setTrack(entity, "rotation", {{0, 10.0}, {20, 100.0}});
    SolverSegment segment = makeSegment(
        QStringLiteral("seg-fractional-spin"), SolverEffect::Spin, 0, 10);
    segment.params.insert(QStringLiteral("angularVelocity"), 6.0);
    segment.params.insert(QStringLiteral("direction"), 1);
    entity.solvers.append(segment);
    addEntity(project, entity);

    MockWorld world;
    const auto rotationAt = [&](double frame)
    {
        const anim::Pose pose = anim::evaluateEntity(
            project, entity.uuid, frame, world);
        return qRadiansToDegrees(std::atan2(pose.world.m12(), pose.world.m11()));
    };

    // Samples sit on integer frames; 5.5 interpolates spin samples 5 and 6.
    // direction +1 spins clockwise, so the angle decreases.
    CHECK_NEAR(rotationAt(5.0), -20.0, 1e-6);
    CHECK_NEAR(rotationAt(6.0), -26.0, 1e-6);
    CHECK_NEAR(rotationAt(5.5), -23.0, 1e-6);
    // After the segment the solved end sample is the implicit left value.
    CHECK_NEAR(rotationAt(10.5), -42.5, 1e-6);

    // Gravity drives x/y; a fractional frame lands between its two samples.
    Project fallProject;
    Entity falling = makeEntity(QStringLiteral("fractional-fall"), 0, 100);
    setTrack(falling, "x", {{0, 0.0}});
    setTrack(falling, "y", {{0, 0.0}});
    SolverSegment gravity = makeSegment(
        QStringLiteral("seg-fractional-gravity"), SolverEffect::Gravity, 0, 10,
        QStringLiteral("ground"));
    gravity.initialVelocity = QPointF(0.0, -30.0);
    falling.solvers.append(gravity);
    addEntity(fallProject, falling);
    addEntity(fallProject, makeEntity(QStringLiteral("ground")));

    MockWorld fallWorld;
    fallWorld.poses.insert(QStringLiteral("ground"),
                           solver::Pose{QPointF(0.0, -500.0), 0.0});
    const auto yAt = [&](double frame)
    {
        return anim::evaluateEntity(fallProject, falling.uuid, frame, fallWorld)
            .world.map(QPointF(0.0, 0.0))
            .y();
    };

    const double y1 = yAt(1.0);
    const double y2 = yAt(2.0);
    const double y15 = yAt(1.5);
    // Falling means Y decreases: y1 > y15 > y2 in Y-up model space.
    CHECK(y15 < y1);
    CHECK(y15 > y2);
    CHECK_NEAR(y15, (y1 + y2) / 2.0, 1e-9);
}

void testParentTransform()
{
    Project project;
    Entity parent = makeEntity(QStringLiteral("parent"));
    parent.transform.x = 100.0;
    parent.transform.y = 50.0;
    parent.transform.rotation = 90.0;
    parent.transform.scaleX = 2.0;
    parent.transform.scaleY = 2.0;
    parent.transform.opacity = 0.5;
    addEntity(project, parent);

    Entity child = makeEntity(QStringLiteral("child"));
    child.parentUuid = QStringLiteral("parent");
    child.transform.x = 10.0;
    child.transform.opacity = 0.5;
    addEntity(project, child);

    MockWorld world;
    const anim::Pose parentPose = anim::evaluateEntity(
        project, QStringLiteral("parent"), 0, world);
    const QPointF parentOrigin = parentPose.world.map(QPointF(0.0, 0.0));
    CHECK_NEAR(parentOrigin.x(), 100.0, 1e-9);
    CHECK_NEAR(parentOrigin.y(), 50.0, 1e-9);

    const anim::Pose childPose = anim::evaluateEntity(
        project, QStringLiteral("child"), 0, world);
    const QPointF origin = childPose.world.map(QPointF(0.0, 0.0));
    const QPointF xUnit = childPose.world.map(QPointF(1.0, 0.0));
    CHECK_NEAR(origin.x(), 100.0, 1e-9);
    CHECK_NEAR(origin.y(), 70.0, 1e-9);
    CHECK_NEAR(xUnit.x() - origin.x(), 0.0, 1e-9);
    CHECK_NEAR(xUnit.y() - origin.y(), 2.0, 1e-9);
    CHECK_NEAR(childPose.opacity, 0.25, 1e-9);
}

void testCanvasSpaceIgnoresParentTransform()
{
    Project project;

    // The parent is animated in every transform component so a leaked parent
    // matrix cannot accidentally agree with the canvas pose at frame 0 only.
    Entity parent = makeEntity(QStringLiteral("canvas-parent"));
    parent.transform.opacity = 0.5;
    setTrack(parent, "x", {{0, 0.0}, {10, 100.0}});
    setTrack(parent, "y", {{0, 0.0}, {10, 50.0}});
    setTrack(parent, "rotation", {{0, 0.0}, {10, 90.0}});
    setTrack(parent, "scaleX", {{0, 1.0}, {10, 2.0}});
    setTrack(parent, "scaleY", {{0, 1.0}, {10, 3.0}});
    addEntity(project, parent);

    Entity canvasChild = makeEntity(QStringLiteral("canvas-child"));
    canvasChild.parentUuid = parent.uuid;
    canvasChild.space = EntitySpace::Canvas;
    canvasChild.transform.x = 10.0;
    canvasChild.transform.y = 20.0;
    canvasChild.transform.rotation = 30.0;
    canvasChild.transform.scaleX = 1.5;
    canvasChild.transform.scaleY = 0.75;
    canvasChild.transform.opacity = 0.5;
    addEntity(project, canvasChild);

    Entity parentChild = canvasChild;
    parentChild.uuid = QStringLiteral("parent-child");
    parentChild.space = EntitySpace::Parent;
    addEntity(project, parentChild);

    MockWorld world;
    const double cos30 = std::cos(qDegreesToRadians(30.0));
    const double sin30 = std::sin(qDegreesToRadians(30.0));

    const auto canvasWorld = [&](int frame) {
        return anim::evaluateEntity(project, canvasChild.uuid, frame, world).world;
    };
    const QTransform atStart = canvasWorld(0);
    const QTransform atEnd = canvasWorld(10);

    // Canvas entities are placed directly on the canvas: identical at both
    // frames even though the parent moved/rotated/scaled between them.
    for (const QTransform& pose : {atStart, atEnd})
    {
        const QPointF origin = pose.map(QPointF(0.0, 0.0));
        const QPointF xUnit = pose.map(QPointF(1.0, 0.0));
        const QPointF yUnit = pose.map(QPointF(0.0, 1.0));
        CHECK_NEAR(origin.x(), 10.0, 1e-9);
        CHECK_NEAR(origin.y(), 20.0, 1e-9);
        CHECK_NEAR(xUnit.x() - origin.x(), 1.5 * cos30, 1e-9);
        CHECK_NEAR(xUnit.y() - origin.y(), 1.5 * sin30, 1e-9);
        CHECK_NEAR(yUnit.x() - origin.x(), -0.75 * sin30, 1e-9);
        CHECK_NEAR(yUnit.y() - origin.y(), 0.75 * cos30, 1e-9);
    }

    // Opacity is not a transform: it still inherits from the parent.
    CHECK_NEAR(anim::evaluateEntity(project, canvasChild.uuid, 10, world).opacity,
               0.25, 1e-9);

    // A parent-space sibling still follows the same parent.
    const anim::Pose parentPose =
        anim::evaluateEntity(project, parent.uuid, 10, world);
    const QPointF expected =
        parentPose.world.map(QPointF(10.0, 20.0));
    const QPointF followed =
        anim::evaluateEntity(project, parentChild.uuid, 10, world)
            .world.map(QPointF(0.0, 0.0));
    CHECK_NEAR(followed.x(), expected.x(), 1e-9);
    CHECK_NEAR(followed.y(), expected.y(), 1e-9);
    CHECK(!nearly(followed.x(), 10.0, 1e-6)
          || !nearly(followed.y(), 20.0, 1e-6));
}

void testCanvasSpaceStillInheritsVisibility()
{
    Project project;

    Entity parent = makeEntity(QStringLiteral("canvas-vis-parent"));
    setTrack(parent, "visible", {{0, 1.0}, {10, 0.0}});
    addEntity(project, parent);

    Entity inheriting = makeEntity(QStringLiteral("canvas-vis-child"));
    inheriting.parentUuid = parent.uuid;
    inheriting.space = EntitySpace::Canvas;
    addEntity(project, inheriting);

    Entity independent = makeEntity(QStringLiteral("canvas-vis-independent"));
    independent.parentUuid = parent.uuid;
    independent.space = EntitySpace::Canvas;
    independent.inheritVisibility = false;
    addEntity(project, independent);

    MockWorld world;
    CHECK(anim::evaluateEntity(project, inheriting.uuid, 5, world).visible);
    CHECK(!anim::evaluateEntity(project, inheriting.uuid, 10, world).visible);
    CHECK(anim::evaluateEntity(project, independent.uuid, 10, world).visible);
}

void testCanvasSpaceStillObeysParentRange()
{
    Project project;
    const Uuid parentUuid = newUuid();
    Entity parent = makeEntity(parentUuid, 0, 10);
    addEntity(project, parent);

    const Uuid childUuid = newUuid();
    Entity child = makeEntity(childUuid, 1, 12);
    child.parentUuid = parentUuid;
    child.space = EntitySpace::Canvas;
    addEntity(project, child);

    QString error;
    CHECK(!validateProject(project, &error));
    CHECK(error.contains(QStringLiteral("超出父实体")));

    project.entities[childUuid].end = parent.end;
    error.clear();
    CHECK(validateProject(project, &error));
}

void testCanvasSpaceSolverUsesCanvasCoordinates()
{
    Project project;

    // A strongly non-identity parent: leaking it into the solver would move or
    // rotate the orbit centre and give a completely different sample.
    Entity parent = makeEntity(QStringLiteral("canvas-solver-parent"), 0, 100);
    parent.transform.x = 120.0;
    parent.transform.y = -60.0;
    parent.transform.rotation = 75.0;
    parent.transform.scaleX = 1.8;
    parent.transform.scaleY = 0.6;
    addEntity(project, parent);

    Entity ground = makeEntity(QStringLiteral("canvas-solver-ground"), 0, 100);
    addEntity(project, ground);

    Entity reference = makeEntity(QStringLiteral("solver-reference"), 0, 100);
    setTrack(reference, "x", {{0, 0.0}});
    setTrack(reference, "y", {{0, 0.0}});
    reference.solvers.append(makeSegment(QStringLiteral("reference-orbit"),
                                         SolverEffect::Orbit, 0, 20,
                                         ground.uuid));
    reference.solvers.last().params.insert(QStringLiteral("periodFrames"), 60.0);
    addEntity(project, reference);

    Entity canvasChild = reference;
    canvasChild.uuid = QStringLiteral("canvas-solver-driven");
    canvasChild.parentUuid = parent.uuid;
    canvasChild.space = EntitySpace::Canvas;
    addEntity(project, canvasChild);

    MockWorld world;
    world.poses.insert(ground.uuid,
                       solver::Pose{QPointF(300.0, -400.0), 0.0});

    anim::Cache referenceCache;
    const anim::Pose referencePose = anim::evaluateEntity(
        project, reference.uuid, 5, world, referenceCache);
    anim::Cache canvasCache;
    const anim::Pose canvasPose = anim::evaluateEntity(
        project, canvasChild.uuid, 5, world, canvasCache);

    // Same start pose, same target in project canvas space: the canvas child
    // must produce the exact same solved pose as the parentless reference.
    CHECK(transformNear(referencePose.world, canvasPose.world, 1e-9));
    CHECK(!nearly(canvasPose.world.dx(), 0.0, 1e-6)
          || !nearly(canvasPose.world.dy(), 0.0, 1e-6));
}

void testVisibilityAndOpacity()
{
    Project project;

    Entity parent = makeEntity(QStringLiteral("vp"));
    parent.transform.opacity = 0.5;
    setTrack(parent, "visible", {{0, 1.0}, {10, 0.0}});
    addEntity(project, parent);

    Entity inheriting = makeEntity(QStringLiteral("vi"));
    inheriting.parentUuid = parent.uuid;
    inheriting.transform.opacity = 0.5;
    addEntity(project, inheriting);

    Entity independent = makeEntity(QStringLiteral("vn"));
    independent.parentUuid = parent.uuid;
    independent.inheritVisibility = false;
    addEntity(project, independent);

    Entity grandchild = makeEntity(QStringLiteral("grandchild"));
    grandchild.parentUuid = inheriting.uuid;
    grandchild.transform.opacity = 0.5;
    addEntity(project, grandchild);

    Entity hiddenParent = makeEntity(QStringLiteral("hidden-parent"));
    hiddenParent.hidden = true;
    addEntity(project, hiddenParent);

    Entity hiddenChild = makeEntity(QStringLiteral("hidden-child"));
    hiddenChild.parentUuid = hiddenParent.uuid;
    addEntity(project, hiddenChild);

    Entity independentHiddenChild = makeEntity(QStringLiteral("hidden-child-independent"));
    independentHiddenChild.parentUuid = hiddenParent.uuid;
    independentHiddenChild.inheritVisibility = false;
    addEntity(project, independentHiddenChild);

    Entity hiddenEntity = makeEntity(QStringLiteral("hidden"));
    hiddenEntity.hidden = true;
    addEntity(project, hiddenEntity);

    Entity invisibleEntity = makeEntity(QStringLiteral("invisible"));
    invisibleEntity.visible = false;
    addEntity(project, invisibleEntity);

    Entity stepVisible = makeEntity(QStringLiteral("step-visible"));
    setTrack(stepVisible, "visible", {{0, 1.0}, {10, 0.0}});
    addEntity(project, stepVisible);

    Entity hiddenStep = makeEntity(QStringLiteral("hidden-step-visible"));
    hiddenStep.hidden = true;
    setTrack(hiddenStep, "visible", {{0, 1.0}, {10, 0.0}});
    addEntity(project, hiddenStep);

    Entity physics = makeEntity(QStringLiteral("physics"));
    setTrack(physics, "physicsInteract", {{0, 1.0}, {10, 0.0}});
    addEntity(project, physics);

    MockWorld world;

    const anim::Pose inheritedAt5 = anim::evaluateEntity(
        project, inheriting.uuid, 5, world);
    CHECK(inheritedAt5.visible);
    CHECK_NEAR(inheritedAt5.opacity, 0.25, 1e-9);

    const anim::Pose grandchildAt5 = anim::evaluateEntity(
        project, grandchild.uuid, 5, world);
    CHECK(grandchildAt5.visible);
    CHECK_NEAR(grandchildAt5.opacity, 0.125, 1e-9);

    CHECK(!anim::evaluateEntity(project, inheriting.uuid, 10, world).visible);
    CHECK(!anim::evaluateEntity(project, grandchild.uuid, 10, world).visible);
    CHECK(anim::evaluateEntity(project, independent.uuid, 10, world).visible);
    CHECK(!anim::evaluateEntity(project, parent.uuid, 10, world).visible);

    // `hidden` is editor-only and never enters the anim pose; only `visible`
    // and inherited parent visibility do.
    CHECK(anim::evaluateEntity(project, hiddenParent.uuid, 0, world).visible);
    CHECK(anim::evaluateEntity(project, hiddenChild.uuid, 0, world).visible);
    CHECK(anim::evaluateEntity(project, independentHiddenChild.uuid, 0, world).visible);
    CHECK(anim::evaluateEntity(project, hiddenEntity.uuid, 0, world).visible);
    CHECK(!anim::evaluateEntity(project, invisibleEntity.uuid, 0, world).visible);

    CHECK(anim::evaluateEntity(project, stepVisible.uuid, 9, world).visible);
    CHECK(!anim::evaluateEntity(project, stepVisible.uuid, 10, world).visible);
    CHECK(anim::evaluateEntity(project, hiddenStep.uuid, 9, world).visible);
    CHECK(!anim::evaluateEntity(project, hiddenStep.uuid, 10, world).visible);
    CHECK(anim::physicsInteractAt(project, physics.uuid, 9));
    CHECK(!anim::physicsInteractAt(project, physics.uuid, 10));
}

void testMissingParentAndCycles()
{
    Project project;

    Entity orphan = makeEntity(QStringLiteral("orphan"));
    orphan.parentUuid = QStringLiteral("missing-parent");
    orphan.transform.x = 5.0;
    orphan.transform.y = 7.0;
    addEntity(project, orphan);

    Entity a = makeEntity(QStringLiteral("cycle-a"));
    a.parentUuid = QStringLiteral("cycle-b");
    a.transform.x = 1.0;
    addEntity(project, a);

    Entity b = makeEntity(QStringLiteral("cycle-b"));
    b.parentUuid = QStringLiteral("cycle-a");
    b.transform.x = 1.0;
    addEntity(project, b);

    Entity self = makeEntity(QStringLiteral("self-parent"));
    self.parentUuid = self.uuid;
    self.transform.x = 3.0;
    addEntity(project, self);

    MockWorld world;
    const QPointF orphanOrigin = anim::evaluateEntity(project, orphan.uuid, 0, world)
                                     .world.map(QPointF(0.0, 0.0));
    CHECK_NEAR(orphanOrigin.x(), 5.0, 1e-9);
    CHECK_NEAR(orphanOrigin.y(), 7.0, 1e-9);

    const QPointF cycleOrigin = anim::evaluateEntity(project, a.uuid, 0, world)
                                    .world.map(QPointF(0.0, 0.0));
    CHECK(std::isfinite(cycleOrigin.x()));
    CHECK(std::isfinite(cycleOrigin.y()));
    CHECK_NEAR(cycleOrigin.x(), 2.0, 1e-9);

    const QPointF selfOrigin = anim::evaluateEntity(project, self.uuid, 0, world)
                                   .world.map(QPointF(0.0, 0.0));
    CHECK_NEAR(selfOrigin.x(), 3.0, 1e-9);

    CHECK(anim::evaluateEntity(project, QStringLiteral("does-not-exist"), 0, world)
              .world.isIdentity());
}

void testMissingTargetFallsBack()
{
    Project project;

    Entity noTarget = makeEntity(QStringLiteral("no-target"));
    setTrack(noTarget, "x", {{0, 0.0}, {20, 100.0}});
    setTrack(noTarget, "y", {{0, 0.0}, {20, 100.0}});
    noTarget.solvers.append(makeSegment(QStringLiteral("seg-no-target"),
                                        SolverEffect::Orbit, 5, 15));
    addEntity(project, noTarget);

    Entity dangling = makeEntity(QStringLiteral("dangling-target"));
    setTrack(dangling, "x", {{0, 0.0}, {20, 100.0}});
    setTrack(dangling, "y", {{0, 0.0}, {20, 100.0}});
    dangling.solvers.append(makeSegment(QStringLiteral("seg-dangling"),
                                        SolverEffect::Orbit, 5, 15,
                                        QStringLiteral("ghost")));
    addEntity(project, dangling);

    MockWorld world;

    CHECK(anim::solverAt(noTarget, 10) != nullptr);
    CHECK(anim::solverAt(dangling, 10) != nullptr);

    const anim::Pose noTargetPose = anim::evaluateEntity(
        project, noTarget.uuid, 10, world);
    const QPointF noTargetOrigin = noTargetPose.world.map(QPointF(0.0, 0.0));
    CHECK_NEAR(noTargetOrigin.x(), 50.0, 1e-9);
    CHECK_NEAR(noTargetOrigin.y(), 50.0, 1e-9);

    const anim::Pose danglingPose = anim::evaluateEntity(
        project, dangling.uuid, 10, world);
    const QPointF danglingOrigin = danglingPose.world.map(QPointF(0.0, 0.0));
    CHECK_NEAR(danglingOrigin.x(), 50.0, 1e-9);
    CHECK_NEAR(danglingOrigin.y(), 50.0, 1e-9);
}

void testSolverAtOpenEnded()
{
    Entity entity = makeEntity(QStringLiteral("open-ended"), 5, 25);
    entity.solvers.append(makeSegment(QStringLiteral("seg-open"),
                                      SolverEffect::Spin, 3, -1));

    CHECK(anim::solverAt(entity, 2) == nullptr);
    CHECK(anim::solverAt(entity, 3) != nullptr);
    CHECK(anim::solverAt(entity, 19) != nullptr);
    CHECK(anim::solverAt(entity, 20) != nullptr);
    CHECK(anim::solverAt(entity, 21) == nullptr);
}

void testCache()
{
    Project project;
    Entity entity = makeEntity(QStringLiteral("cached"), 0, 100);
    setTrack(entity, "x", {{0, 100.0}});
    entity.solvers.append(makeSegment(QStringLiteral("seg-cache"),
                                      SolverEffect::Orbit, 0, 30,
                                      QStringLiteral("origin")));
    entity.solvers.first().params.insert(QStringLiteral("periodFrames"), 60.0);
    addEntity(project, entity);

    addEntity(project, makeEntity(QStringLiteral("origin")));

    MockWorld world;
    world.poses.insert(QStringLiteral("origin"),
                       solver::Pose{QPointF(0.0, 0.0), 0.0});

    anim::Cache cache;
    const anim::Pose first = anim::evaluateEntity(project, entity.uuid, 15, world, cache);
    const int queriesAfterFirst = world.poseQueries;
    CHECK(queriesAfterFirst > 0);

    const anim::Pose second = anim::evaluateEntity(project, entity.uuid, 15, world, cache);
    CHECK(world.poseQueries == queriesAfterFirst);
    CHECK_NEAR(second.world.map(QPointF(0.0, 0.0)).x(),
               first.world.map(QPointF(0.0, 0.0)).x(), 1e-12);

    cache.clearEntity(entity.uuid);
    anim::evaluateEntity(project, entity.uuid, 15, world, cache);
    CHECK(world.poseQueries > queriesAfterFirst);

    cache.clear();
    CHECK(cache.poses.isEmpty());
    CHECK(cache.solverResults.isEmpty());
}

// A shared solver store answers every frame of a segment after one solve; the
// owning layer (EditorSession) clears it after an edit, so exactly one new
// solve per edit reaches the solver.
void testSharedSolverCache()
{
    Project project;
    Entity entity = makeEntity(QStringLiteral("shared-driven"), 0, 200);
    entity.solvers.append(makeSegment(QStringLiteral("seg-shared"),
                                      SolverEffect::Orbit, 0, 120,
                                      QStringLiteral("shared-origin")));
    entity.solvers.first().params.insert(QStringLiteral("periodFrames"), 60.0);
    addEntity(project, entity);
    addEntity(project, makeEntity(QStringLiteral("shared-origin")));

    MockWorld world;
    world.poses.insert(QStringLiteral("shared-origin"),
                       solver::Pose{QPointF(0.0, 0.0), 0.0});

    QHash<QString, solver::Result> shared;
    const int before = anim::solverEvaluationCount();

    anim::Cache first;
    first.sharedSolverResults = &shared;
    for (int frame = 0; frame < 100; ++frame)
        anim::evaluateEntity(project, entity.uuid, frame, world, first);
    CHECK(anim::solverEvaluationCount() == before + 1);
    CHECK(first.solverResults.size() == 1);
    CHECK(shared.size() == 1);

    // Poses are per-call; a new paint reuses the solver samples but evaluates
    // only the frame it asks for.
    anim::Cache second;
    second.sharedSolverResults = &shared;
    const anim::Pose cachedPose =
        anim::evaluateEntity(project, entity.uuid, 37, world, second);
    CHECK(anim::solverEvaluationCount() == before + 1);
    CHECK(second.poses.size() == 1);
    CHECK(first.poses.value(entity.uuid).size() == 100);

    // Cache::clear() only drops local entries; the shared store survives.
    first.clear();
    CHECK(first.solverResults.isEmpty());
    CHECK(!shared.isEmpty());
    CHECK(anim::solverEvaluationCount() == before + 1);

    // A cache without the shared store has to solve again and agrees.
    anim::Cache fresh;
    const anim::Pose freshPose =
        anim::evaluateEntity(project, entity.uuid, 37, world, fresh);
    CHECK(anim::solverEvaluationCount() == before + 2);
    CHECK_NEAR(cachedPose.world.map(QPointF(0.0, 0.0)).x(),
               freshPose.world.map(QPointF(0.0, 0.0)).x(), 1e-12);
    CHECK_NEAR(cachedPose.world.map(QPointF(0.0, 0.0)).y(),
               freshPose.world.map(QPointF(0.0, 0.0)).y(), 1e-12);

    // Editing the orbit target animation invalidates the owner's store; the
    // next 100 frames solve exactly once against the new target pose.
    world.poses.insert(QStringLiteral("shared-origin"),
                       solver::Pose{QPointF(40.0, 10.0), 0.0});
    shared.clear();
    anim::Cache afterEdit;
    afterEdit.sharedSolverResults = &shared;
    const anim::Pose movedPose =
        anim::evaluateEntity(project, entity.uuid, 37, world, afterEdit);
    CHECK(anim::solverEvaluationCount() == before + 3);
    for (int frame = 0; frame < 100; ++frame)
        anim::evaluateEntity(project, entity.uuid, frame, world, afterEdit);
    CHECK(anim::solverEvaluationCount() == before + 3);
    CHECK(!nearly(movedPose.world.map(QPointF(0.0, 0.0)).x(),
                  cachedPose.world.map(QPointF(0.0, 0.0)).x(), 1e-9));
}

// Whole-frame sampling through the anim entry points: every public parameter,
// content numbers and HTML variables share one eased progress; booleans are
// step values; an entity without keyframes falls back to its static state.
void testWholeFrameSample()
{
    Entity entity = makeEntity(QStringLiteral("sample"), 100, 200);
    entity.transform.x = 5.0;
    entity.transform.y = 6.0;
    entity.transform.rotation = 7.0;
    entity.transform.scaleX = 0.5;
    entity.transform.scaleY = 0.25;
    entity.transform.opacity = 0.4;
    entity.content.kind = ContentKind::Text;
    entity.content.text.text = QStringLiteral("PV");
    entity.content.text.pixelSize = 10;
    entity.content.text.lineHeight = 1.0;

    const KeyframeSample plain = entitySampleAt(entity, 50.0);
    CHECK_NEAR(plain.x, 5.0, 1e-9);
    CHECK_NEAR(plain.y, 6.0, 1e-9);
    CHECK_NEAR(plain.rotation, 7.0, 1e-9);
    CHECK_NEAR(plain.scaleX, 0.5, 1e-9);
    CHECK_NEAR(plain.scaleY, 0.25, 1e-9);
    CHECK_NEAR(plain.opacity, 0.4, 1e-9);
    CHECK_NEAR(plain.content.value(QStringLiteral("pixelSize")).toDouble(), 10.0,
               1e-9);
    CHECK_NEAR(plain.content.value(QStringLiteral("lineHeight")).toDouble(), 1.0,
               1e-9);

    Keyframe a;
    a.frame = 0;
    a.x = 0.0;
    a.y = 0.0;
    a.rotation = 0.0;
    a.scaleX = 1.0;
    a.scaleY = 1.0;
    a.opacity = 1.0;
    a.visible = true;
    a.physicsInteract = false;
    a.content.insert(QStringLiteral("pixelSize"), 20.0);
    a.content.insert(QStringLiteral("lineHeight"), 1.0);
    a.htmlVars.insert(QStringLiteral("progress"), 0.0);

    Keyframe b = a;
    b.frame = 10;
    b.x = 100.0;
    b.y = 50.0;
    b.rotation = 90.0;
    b.scaleX = 2.0;
    b.scaleY = 3.0;
    b.opacity = 0.2;
    b.visible = false;
    b.physicsInteract = true;
    b.content.insert(QStringLiteral("pixelSize"), 120.0);
    b.content.insert(QStringLiteral("lineHeight"), 2.0);
    b.htmlVars.insert(QStringLiteral("progress"), 10.0);
    entity.keyframes = {a, b};

    const KeyframeSample mid = entitySampleAt(entity, 5.0);
    CHECK_NEAR(mid.x, 50.0, 1e-9);
    CHECK_NEAR(mid.y, 25.0, 1e-9);
    CHECK_NEAR(mid.rotation, 45.0, 1e-9);
    CHECK_NEAR(mid.scaleX, 1.5, 1e-9);
    CHECK_NEAR(mid.scaleY, 2.0, 1e-9);
    CHECK_NEAR(mid.opacity, 0.6, 1e-9);
    CHECK_NEAR(mid.content.value(QStringLiteral("pixelSize")).toDouble(), 70.0,
               1e-9);
    CHECK_NEAR(mid.content.value(QStringLiteral("lineHeight")).toDouble(), 1.5,
               1e-9);
    CHECK_NEAR(mid.htmlVars.value(QStringLiteral("progress")).toDouble(), 5.0,
               1e-9);
    CHECK(mid.visible);
    CHECK(!mid.physicsInteract);

    // A fractional project frame maps to a fractional relative frame.
    entity.start = 100;
    const KeyframeSample fractional = entitySampleAt(entity, 2.5);
    CHECK_NEAR(fractional.x, 25.0, 1e-9);
    CHECK_NEAR(fractional.htmlVars.value(QStringLiteral("progress")).toDouble(),
               2.5, 1e-9);

    // Keyframes at the end boundary are ordinary interpolation targets.
    QVector<Keyframe> boundary = {a, b};
    boundary[1].frame = 100;
    entity.keyframes = boundary;
    CHECK_NEAR(entitySampleAt(entity, 50.0).x, 50.0, 1e-9);
}

// A manifest may declare more HTML variables than a keyframe mentions.  The
// defaults passed by the render call sites must fill the rest, otherwise a
// partially authored keyframe silently drops every other variable.
void testHtmlVarDefaultsFromManifest()
{
    Entity entity = makeEntity(QStringLiteral("vars"), 0, 10);
    entity.content.kind = ContentKind::Asset;
    entity.content.asset.type = AssetType::Html;

    QJsonObject declared;
    declared.insert(QStringLiteral("progress"), 0.25);
    declared.insert(QStringLiteral("intensity"), 0.5);
    // Non-number variables never enter a sample; they stay with the page.
    declared.insert(QStringLiteral("label"), QStringLiteral("intro"));

    // The keyframe only sets `progress`; `intensity` must keep its default.
    Keyframe key;
    key.frame = 5;
    key.htmlVars.insert(QStringLiteral("progress"), 1.0);
    entity.keyframes = {key};

    const KeyframeSample sampled = entitySampleAt(entity, 5.0, declared);
    CHECK_NEAR(
        sampled.htmlVars.value(QStringLiteral("progress")).toDouble(), 1.0,
        1e-9);
    CHECK_NEAR(
        sampled.htmlVars.value(QStringLiteral("intensity")).toDouble(), 0.5,
        1e-9);

    // One keyframe: the defaults also hold before it.
    const KeyframeSample before = entitySampleAt(entity, 0.0, declared);
    CHECK_NEAR(
        before.htmlVars.value(QStringLiteral("progress")).toDouble(), 1.0,
        1e-9);
    CHECK_NEAR(
        before.htmlVars.value(QStringLiteral("intensity")).toDouble(), 0.5,
        1e-9);

    // Between two keys that both omit `intensity` it is interpolated against
    // its own default, so it stays put instead of disappearing.
    Keyframe later = key;
    later.frame = 10;
    later.htmlVars.insert(QStringLiteral("progress"), 3.0);
    entity.keyframes = {key, later};
    const KeyframeSample mid = entitySampleAt(entity, 7.5, declared);
    CHECK_NEAR(mid.htmlVars.value(QStringLiteral("progress")).toDouble(), 2.0,
               1e-9);
    CHECK_NEAR(mid.htmlVars.value(QStringLiteral("intensity")).toDouble(), 0.5,
               1e-9);

    // No keyframes at all: the sample is exactly the declared defaults.
    entity.keyframes.clear();
    const KeyframeSample plain = entitySampleAt(entity, 3.0, declared);
    CHECK_NEAR(
        plain.htmlVars.value(QStringLiteral("progress")).toDouble(), 0.25,
        1e-9);
    CHECK_NEAR(
        plain.htmlVars.value(QStringLiteral("intensity")).toDouble(), 0.5,
        1e-9);

    // Callers that pass no defaults keep their old empty map.
    CHECK(entitySampleAt(entity, 3.0).htmlVars.isEmpty());
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);

    testNormalTracks();
    testWholeFrameSample();
    testHtmlVarDefaultsFromManifest();
    testFractionalTracks();
    testPivotFormula();
    testGravitySegment();
    testBlackHoleCaptureScale();
    testSpinSegment();
    testFractionalSolverSegment();
    testOrbitSegmentMiddle();
    testSegmentEndContinuity();
    testAutomaticStopAnchorsNextKey();
    testParentTransform();
    testCanvasSpaceIgnoresParentTransform();
    testCanvasSpaceStillInheritsVisibility();
    testCanvasSpaceStillObeysParentRange();
    testCanvasSpaceSolverUsesCanvasCoordinates();
    testVisibilityAndOpacity();
    testMissingParentAndCycles();
    testMissingTargetFallsBack();
    testSolverAtOpenEnded();
    testCache();
    testSharedSolverCache();

    QTextStream(stdout) << QStringLiteral("%1 checks, %2 failure(s)\n")
                               .arg(gChecks)
                               .arg(gFailures);
    return gFailures == 0 ? 0 : 1;
}
