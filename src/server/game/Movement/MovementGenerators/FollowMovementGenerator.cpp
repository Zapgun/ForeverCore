/*
 * This file is part of the TrinityCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "FollowMovementGenerator.h"
#include "Creature.h"
#include "CreatureAI.h"
#include "GameTime.h"
#include "MoveSpline.h"
#include "MoveSplineInit.h"
#include "Optional.h"
#include "PathGenerator.h"
#include "Pet.h"
#include "Unit.h"
#include "Player.h"
#include "WorldSession.h"
#include <algorithm>
#include <cmath>

// Target drift (yards) a follower tolerates before re-pathing a follow spline that is still in
// flight when no velocity estimate is available. 2.5y at run speed is ~0.35 s of leader movement.
static constexpr float FOLLOW_BOT_REPATH_DIST = 2.5f;
// With a velocity estimate the next spline is aimed ahead of the leader instead; keep it unless
// the leader has gone past the lookahead or is no longer where the estimate put it.
static constexpr float FOLLOW_BOT_PREDICTION_ERROR_DIST = 2.5f;
static constexpr float FOLLOW_BOT_PREDICT_DISTANCE = 7.0f;
static constexpr float FOLLOW_BOT_PREDICT_MIN_SECONDS = 0.75f;
static constexpr float FOLLOW_BOT_PREDICT_MAX_SECONDS = 1.4f;

static float MovementDirectionOffset(uint64 directionFlags)
{
    switch (directionFlags)
    {
        case MOVEMENTFLAG_NONE:
        case MOVEMENTFLAG_FORWARD:
        case MOVEMENTFLAG_FORWARD | MOVEMENTFLAG_BACKWARD:
        case MOVEMENTFLAG_STRAFE_LEFT | MOVEMENTFLAG_STRAFE_RIGHT:
        case MOVEMENTFLAG_FORWARD | MOVEMENTFLAG_STRAFE_LEFT | MOVEMENTFLAG_STRAFE_RIGHT:
        case MOVEMENTFLAG_FORWARD | MOVEMENTFLAG_BACKWARD | MOVEMENTFLAG_STRAFE_LEFT | MOVEMENTFLAG_STRAFE_RIGHT:
            return 0.0f;
        case MOVEMENTFLAG_BACKWARD:
        case MOVEMENTFLAG_BACKWARD | MOVEMENTFLAG_STRAFE_LEFT | MOVEMENTFLAG_STRAFE_RIGHT:
            return static_cast<float>(M_PI);
        case MOVEMENTFLAG_STRAFE_LEFT:
        case MOVEMENTFLAG_FORWARD | MOVEMENTFLAG_BACKWARD | MOVEMENTFLAG_STRAFE_LEFT:
            return static_cast<float>(M_PI / 2);
        case MOVEMENTFLAG_FORWARD | MOVEMENTFLAG_STRAFE_LEFT:
            return static_cast<float>(M_PI / 4);
        case MOVEMENTFLAG_BACKWARD | MOVEMENTFLAG_STRAFE_LEFT:
            return static_cast<float>(3 * M_PI / 4);
        case MOVEMENTFLAG_STRAFE_RIGHT:
        case MOVEMENTFLAG_FORWARD | MOVEMENTFLAG_BACKWARD | MOVEMENTFLAG_STRAFE_RIGHT:
            return static_cast<float>(-M_PI / 2);
        case MOVEMENTFLAG_FORWARD | MOVEMENTFLAG_STRAFE_RIGHT:
            return static_cast<float>(-M_PI / 4);
        case MOVEMENTFLAG_BACKWARD | MOVEMENTFLAG_STRAFE_RIGHT:
            return static_cast<float>(-3 * M_PI / 4);
        default:
            return 0.0f;
    }
}

// Best-effort ground velocity of the follow target, yards per second. Server-driven units already
// know the spline they are on; player-controlled units only expose their movement flags, so strafing
// and backpedalling are reduced to the same directional model the spell targeting code uses.
static bool EstimateTargetVelocity(Unit const* target, float& velocityX, float& velocityY, float& velocityZ)
{
    velocityX = velocityY = velocityZ = 0.0f;
    if (!target || !target->isMoving())
        return false;

    if (!target->movespline->Finalized())
    {
        Movement::Location const now = target->movespline->ComputePosition();
        Movement::Location const future = target->movespline->ComputePosition(1000);
        velocityX = future.x - now.x;
        velocityY = future.y - now.y;
        velocityZ = future.z - now.z;
        return velocityX * velocityX + velocityY * velocityY + velocityZ * velocityZ > 0.01f;
    }

    uint64 const directionFlags = uint64(target->m_movementInfo.GetMovementFlags() &
        (MOVEMENTFLAG_FORWARD | MOVEMENTFLAG_BACKWARD | MOVEMENTFLAG_STRAFE_LEFT | MOVEMENTFLAG_STRAFE_RIGHT));
    if (!directionFlags)
        return false;

    MovementFlags const moveFlags = target->m_movementInfo.GetMovementFlags();
    UnitMoveType moveType = MOVE_RUN;
    if (moveFlags & MOVEMENTFLAG_FLYING)
        moveType = MOVE_FLIGHT;
    else if (moveFlags & MOVEMENTFLAG_SWIMMING)
        moveType = MOVE_SWIM;
    else if (directionFlags == MOVEMENTFLAG_BACKWARD)
        moveType = MOVE_RUN_BACK;
    else if (moveFlags & MOVEMENTFLAG_WALKING)
        moveType = MOVE_WALK;

    float const speed = target->GetSpeed(moveType);
    float const angle = target->GetOrientation() + MovementDirectionOffset(directionFlags);
    velocityX = std::cos(angle) * speed;
    velocityY = std::sin(angle) * speed;
    return speed > 0.1f;
}

static void DoMovementInform(Unit* owner, Unit* target)
{
    if (owner->GetTypeId() != TYPEID_UNIT)
        return;

    if (CreatureAI* AI = owner->ToCreature()->AI())
        AI->MovementInform(FOLLOW_MOTION_TYPE, target->GetGUID().GetCounter());
}

FollowMovementGenerator::FollowMovementGenerator(Unit* target, float range, Optional<ChaseAngle> angle, Optional<Milliseconds> duration,
    bool ignoreTargetWalk /*= false*/, Scripting::v2::ActionResultSetter<MovementStopReason>&& scriptResult /*= {}*/)
    : AbstractFollower(ASSERT_NOTNULL(target)), _range(range), _angle(angle), _ignoreTargetWalk(ignoreTargetWalk), _checkTimer(CHECK_INTERVAL)
{
    Priority = MOTION_PRIORITY_NORMAL;
    Flags = MOVEMENTGENERATOR_FLAG_INITIALIZATION_PENDING;
    BaseUnitState = UNIT_STATE_FOLLOW;
    ScriptResult = std::move(scriptResult);
    if (duration)
        _duration.emplace(*duration);
}
FollowMovementGenerator::~FollowMovementGenerator() = default;

// A pet following its owner holds a true formation flank (hunter pets dead left at 90 degrees) instead of
// trailing anywhere inside the stock chase-angle band. The official client shows the pet settling exactly
// beside the owner, so the loose stickiness of curAngle and the +-45 degree tolerance do not apply there.
static bool IsExactFormationFollower(Unit* owner, Unit const* target)
{
    Pet const* pet = owner->ToPet();
    return pet && target && pet->GetOwnerGUID() == target->GetGUID();
}

// Arrival tolerance to the exact formation slot. Vanilla pets realign on even small leader movement,
// so this is deliberately tight: at ~4 y out, 0.5 y of slot error is visible.
static constexpr float FORMATION_ARRIVE_DIST = 0.5f;
// Official follow splines cluster at a ~1079 ms MoveTime (capture, build 71139): speed is encoded through
// the spline duration, and the duration outlasts the 300-850 ms repath gap so splines never complete.
static constexpr float FORMATION_SPLINE_SECONDS = 1.079f;
// Fastest a formation pet may run as a multiple of the leader's speed: the capture tops out ~24 y/s.
static constexpr float FORMATION_MAX_SPEED_MULT = 2.6f;
// Isolation switch for the duration-encoded velocity experiment (currently off: constant unit speed).
static constexpr bool FORMATION_DURATION_VELOCITY_ENABLED = true;
// Formation pets settle closer than the stock combat-reach padding implies: ~2/3 of the stock distance.
static constexpr float FORMATION_REST_DIST_MULT = 2.0f / 3.0f;

// Vanilla settle dwell: when the leader stops, the pet rides out its in-flight spline, sits at the
// overshoot point for about a second, and only then gets the reposition command. The timer filters
// stutter-steps: move again inside the window and no reposition ever triggers.
static constexpr uint32 FORMATION_SETTLE_DWELL_MS = 1000;

// The follow range passed to GetNearPoint for a formation pet: scales the whole settle distance
// (combat reaches + follow range) down, not just the range component.
static float FormationSlotRange(Unit const* owner, Unit const* target, float range)
{
    float const padding = target->GetCombatReach() + owner->GetCombatReach();
    return (padding + range) * FORMATION_REST_DIST_MULT - padding;
}

static bool PositionOkay(Unit* owner, Unit* target, float range, Optional<ChaseAngle> angle = {})
{
    if (angle && IsExactFormationFollower(owner, target))
    {
        // Lockstep formation: measure the distance to the exact slot point rather than a radius around the
        // leader. The radius test let the leader move several yards before the pet reacted at all; the slot
        // test breaks position on any leader movement bigger than the tolerance, and subsumes the angle check.
        float slotX, slotY, slotZ;
        target->GetNearPoint(owner, slotX, slotY, slotZ, FormationSlotRange(owner, target, range), target->ToAbsoluteAngle(angle->RelativeAngle));
        return owner->GetExactDist2dSq(slotX, slotY) < FORMATION_ARRIVE_DIST * FORMATION_ARRIVE_DIST;
    }

    if (!owner->IsInDist(target, owner->GetCombatReach() + target->GetCombatReach() + range))
        return false;

    return !angle || angle->IsAngleOkay(target->GetRelativeAngle(owner));
}

bool FollowMovementGenerator::Initialize(Unit* owner)
{
    RemoveFlag(MOVEMENTGENERATOR_FLAG_INITIALIZATION_PENDING | MOVEMENTGENERATOR_FLAG_DEACTIVATED);
    AddFlag(MOVEMENTGENERATOR_FLAG_INITIALIZED | MOVEMENTGENERATOR_FLAG_INFORM_ENABLED);

    UpdatePetSpeed(owner);
    _path = nullptr;
    _lastTargetPosition.reset();
    _lastLaunchMs = 0;
    _targetVelocityX = _targetVelocityY = _targetVelocityZ = 0.0f;
    _predictedRepathDist = 0.0f;
    // Pets and guardians of a player are throttled too: the stock rule re-launches on ANY leader movement, and each relaunch used
    // to arrive as a stop packet plus new spline on a player-owned pet (Karrz, Ironforge 2026-10-26: a bot hunter's wolf). Pet
    // splines now merge freely on the client (official capture shows ~70% mid-flight replacement), but the throttle still keeps
    // relaunches at follow cadence instead of one per tick and aims them ahead of the leader.
    Player const* playerOwner = owner->ToPlayer();
    _throttleRepath = (playerOwner && playerOwner->GetSession() && playerOwner->GetSession()->IsBot())
        || (!owner->IsPlayer() && owner->GetCharmerOrOwnerGUID().IsPlayer());
    return true;
}

bool FollowMovementGenerator::Reset(Unit* owner)
{
    RemoveFlag(MOVEMENTGENERATOR_FLAG_DEACTIVATED);

    return Initialize(owner);
}

bool FollowMovementGenerator::Update(Unit* owner, uint32 diff)
{
    // owner might be dead or gone
    if (!owner || !owner->IsAlive())
        return false;

    // our target might have gone away
    Unit* const target = GetTarget();
    if (!target || !target->IsInWorld())
        return false;

    if (_duration)
    {
        _duration->Update(diff);
        if (_duration->Passed())
        {
            owner->StopMoving();
            DoMovementInform(owner, target);
            return false;
        }
    }

    if (owner->HasUnitState(UNIT_STATE_NOT_MOVE) || owner->IsMovementPreventedByCasting())
    {
        _path = nullptr;
        owner->StopMoving();
        _lastTargetPosition.reset();
        return true;
    }

    float range = _range;
    if (Creature* cOwner = owner->ToCreature())
        if (cOwner->IsIgnoringChaseRange())
            range = 0.0f;

    _checkTimer.Update(diff);
    if (_checkTimer.Passed())
    {
        _checkTimer.Reset(CHECK_INTERVAL);
        // Formation pets: never settle mid-run. Capture analysis showed the settle branch firing every
        // ~450ms while cruising in formation - the pet now genuinely holds the tight slot tolerance, so
        // PositionOkay passes mid-flight, StopMoving aborts the healthy spline, the facing turn emits,
        // and the next check relaunches movement. The move-face-move churn is the visible position jank.
        // While the leader moves, in-position is the cruising state, not a reason to stop; the repath
        // logic owns corrections. Settle only once the leader is stationary.
        bool const settleBlocked = IsExactFormationFollower(owner, target) && (target->isMoving() || !owner->movespline->Finalized());
        // TEMP DIAGNOSTIC: when the facing-relevant scenario holds (formation pet, leader stationary, spline
        // finalized, facing not yet done) log which gate blocks the settle, once a second.
        if (IsExactFormationFollower(owner, target) && !target->isMoving() && owner->movespline->Finalized() && !_settleFacingDone)
        {
            uint32 const nowMs = GameTime::GetGameTimeMS();
            if (nowMs - _settleDiagMs > 1000)
            {
                _settleDiagMs = nowMs;
                TC_LOG_ERROR("pets.follow", "settle-diag: posOk={} inform={} restMs={} followMove={}",
                    PositionOkay(owner, target, range, _angle), HasFlag(MOVEMENTGENERATOR_FLAG_INFORM_ENABLED),
                    nowMs - _petRestMs, owner->HasUnitState(UNIT_STATE_FOLLOW_MOVE));
            }
        }
        if (!settleBlocked && HasFlag(MOVEMENTGENERATOR_FLAG_INFORM_ENABLED) && PositionOkay(owner, target, range, _angle))
        {
            RemoveFlag(MOVEMENTGENERATOR_FLAG_INFORM_ENABLED);
            _path = nullptr;
            owner->StopMoving();
            _lastTargetPosition.reset();
            // Theory under test: the turn is dropped when it arrives before the client has visually settled
            // the unit at its waypoint. Require a beat of continuous rest after spline finalization first.
            if (IsExactFormationFollower(owner, target) && !_settleFacingDone &&
                GameTime::GetGameTimeMS() - _petRestMs >= 300)
            {
                owner->SetFacingTo(target->GetOrientation());    // settled pets take the leader's facing, as on live
                _settleFacingDone = true;    // once per settle: the branch re-fires every check interval otherwise
            }
            DoMovementInform(owner, target);
            return true;
        }
    }

    if (owner->HasUnitState(UNIT_STATE_FOLLOW_MOVE) && owner->movespline->Finalized())
    {
        RemoveFlag(MOVEMENTGENERATOR_FLAG_INFORM_ENABLED);
        _path = nullptr;
        owner->ClearUnitState(UNIT_STATE_FOLLOW_MOVE);
        DoMovementInform(owner, target);
    }

    // Player-side followers: while a follow spline is still in flight, do not re-path for every
    // step of the leader. The stock rule re-launches on ANY target movement; for a player unit or
    // player-owned pet every launch is a client stop packet plus a new spline, which restarts the
    // locomotion animation. A velocity-estimated spline is aimed ahead of the leader and is kept
    // until the leader either outruns the lookahead or diverges from the estimate (a stop or turn).
    if (_throttleRepath && _lastTargetPosition && owner->HasUnitState(UNIT_STATE_FOLLOW_MOVE) && !owner->movespline->Finalized())
    {
        bool predictionWrong = false;
        bool const hasVelocity = _predictedRepathDist > 0.0f &&
            _targetVelocityX * _targetVelocityX + _targetVelocityY * _targetVelocityY + _targetVelocityZ * _targetVelocityZ > 0.01f;
        if (hasVelocity && _lastLaunchMs)
        {
            float const elapsedSeconds = float(GameTime::GetGameTimeMS() - _lastLaunchMs) / 1000.0f;
            float const expectedX = _lastTargetPosition->GetPositionX() + _targetVelocityX * elapsedSeconds;
            float const expectedY = _lastTargetPosition->GetPositionY() + _targetVelocityY * elapsedSeconds;
            float const errorX = target->GetPositionX() - expectedX;
            float const errorY = target->GetPositionY() - expectedY;
            // Use horizontal error only: ground terrain makes the exact Z prediction diverge even
            // when the leader is still moving in the predicted direction.
            predictionWrong = errorX * errorX + errorY * errorY >= FOLLOW_BOT_PREDICTION_ERROR_DIST * FOLLOW_BOT_PREDICTION_ERROR_DIST;
        }

        float const repathDist = hasVelocity ? _predictedRepathDist : FOLLOW_BOT_REPATH_DIST;
        if (!predictionWrong && _lastTargetPosition->GetExactDistSq(target->GetPosition()) < repathDist * repathDist)
            return true;
    }

    if (target->isMoving())
        _targetLastMoveMs = GameTime::GetGameTimeMS();
    // The pet's own rest clock: reset continuously while a spline is in flight, freezes when it finalizes.
    if (!owner->movespline->Finalized())
        _petRestMs = GameTime::GetGameTimeMS();

    bool targetShifted = !_lastTargetPosition || _lastTargetPosition->GetExactDistSq(target->GetPosition()) > 0.0f;
    if (!targetShifted && _lastTargetPosition && IsExactFormationFollower(owner, target))
    {
        // Turning in place moves the flank slot sideways just as stepping does; vanilla pets realign either way.
        // The threshold must move the slot by more than the 0.5 y arrival tolerance, or the trigger resets the
        // rotation reference without a launch and cumulative rotation can never build up: ~0.15 rad is 0.6 y of
        // arc at the 4 y slot.
        float const turn = std::fabs(Position::NormalizeOrientation(target->GetOrientation() - _lastTargetPosition->GetOrientation()));
        targetShifted = turn > 0.15f;
    }

    // Dwell gate: the settle clock starts at the LATER of the leader stopping and the pet reaching its
    // final waypoint - the pet is still riding out its spline when the leader stops, and the live pause
    // is visible AT the overshoot point. Return without consuming the shift so the launch fires as soon
    // as the dwell elapses.
    uint32 const dwellStart = std::max(_targetLastMoveMs, _petRestMs);
    bool const dwellElapsed = GameTime::GetGameTimeMS() - dwellStart >= FORMATION_SETTLE_DWELL_MS;
    if (targetShifted && IsExactFormationFollower(owner, target) && !target->isMoving() && !dwellElapsed)
        return true;

    // A fully stopped leader produces no shift, so shift-triggered launches can never drive the vanilla
    // return-to-heel: once the dwell elapses, a stationary formation pet that is out of position must
    // trigger on its own. PositionOkay inside the launch path does the actual out-of-position test.
    bool const stationaryHeel = !targetShifted && IsExactFormationFollower(owner, target) && !target->isMoving() &&
        _lastTargetPosition && dwellElapsed;

    if (targetShifted || stationaryHeel)
    {
        if (targetShifted)
            _lastTargetPosition = target->GetPosition();
        // The +FOLLOW_RANGE_TOLERANCE hysteresis must not reach formation pets: their arrival test measures
        // the distance to the slot point, and inflating the range shifts that point a yard outward - the pet
        // settles at the true slot and then counts as in-position over a dead zone of a yard or more, which
        // is exactly the "nothing happens until the leader gets some distance away" behavior.
        if (owner->HasUnitState(UNIT_STATE_FOLLOW_MOVE) || !PositionOkay(owner, target,
            range + (IsExactFormationFollower(owner, target) ? 0.0f : FOLLOW_RANGE_TOLERANCE)))
        {
            if (!_path)
                _path = std::make_unique<PathGenerator>(owner);

            float x, y, z;

            // select angle
            float tAngle;
            float const curAngle = target->GetRelativeAngle(owner);
            if (_angle && IsExactFormationFollower(owner, target))
                // Formation pets always aim at the nominal flank: the stock stickiness below converges no further
                // than the edge of the tolerance band, which left the pet trailing behind-left instead of beside.
                tAngle = _angle->RelativeAngle;
            else if (!_angle || _angle->IsAngleOkay(curAngle))
                tAngle = curAngle;
            else
            {
                float const diffUpper = Position::NormalizeOrientation(curAngle - _angle->UpperBound());
                float const diffLower = Position::NormalizeOrientation(_angle->LowerBound() - curAngle);
                if (diffUpper < diffLower)
                    tAngle = _angle->UpperBound();
                else
                    tAngle = _angle->LowerBound();
            }

            target->GetNearPoint(owner, x, y, z,
                IsExactFormationFollower(owner, target) ? FormationSlotRange(owner, target, range) : range,
                target->ToAbsoluteAngle(tAngle));
            float const baseX = x, baseY = y, baseZ = z;

            bool const formationPet = IsExactFormationFollower(owner, target);

            float velocityX = 0.0f, velocityY = 0.0f, velocityZ = 0.0f;
            float predictedRepathDist = 0.0f;
            bool predicted = false;
            if (_throttleRepath && EstimateTargetVelocity(target, velocityX, velocityY, velocityZ))
            {
                // Low-pass the velocity estimate for formation pets: capture analysis shows our pet re-aims a
                // median of 34deg at every ~280ms repath because positional noise in the estimate swings the
                // 7y lead point sideways by yards, and the re-aim churn is the visible jank. EMA per repath
                // (~450ms time constant at the typical cadence). Sharp reversals snap instead of blending so
                // responsiveness is kept where it matters.
                if (formationPet)
                {
                    float const dot = velocityX * _aimVelX + velocityY * _aimVelY;
                    float const newLen = std::sqrt(velocityX * velocityX + velocityY * velocityY);
                    float const oldLen = std::sqrt(_aimVelX * _aimVelX + _aimVelY * _aimVelY);
                    bool const reversal = oldLen > 0.1f && dot < 0.0f;
                    float constexpr alpha = 0.45f;
                    if (reversal || oldLen <= 0.1f)
                    {
                        _aimVelX = velocityX;
                        _aimVelY = velocityY;
                        _aimVelZ = velocityZ;
                    }
                    else
                    {
                        _aimVelX = _aimVelX * (1.0f - alpha) + velocityX * alpha;
                        _aimVelY = _aimVelY * (1.0f - alpha) + velocityY * alpha;
                        _aimVelZ = _aimVelZ * (1.0f - alpha) + velocityZ * alpha;
                    }
                    // renormalize to the raw speed so the lead distance stays honest
                    float const smLen = std::sqrt(_aimVelX * _aimVelX + _aimVelY * _aimVelY);
                    if (smLen > 0.1f && newLen > 0.1f)
                    {
                        float const scale = newLen / smLen;
                        velocityX = _aimVelX * scale;
                        velocityY = _aimVelY * scale;
                        velocityZ = _aimVelZ * scale;
                    }
                }
                float const targetSpeed = std::sqrt(velocityX * velocityX + velocityY * velocityY + velocityZ * velocityZ);
                if (targetSpeed > 0.1f)
                {
                    // Formation pets aim at the officially measured lead (~7 y ahead of the leader): the
                    // overshoot when the leader stops is genuine live behavior, confirmed both in the
                    // capture geometry and in-game. The repath hold is decoupled and short (~0.45 s, inside
                    // the official 300-850 ms band) so replacements always land mid-flight.
                    float const predictDist = formationPet ? 7.0f : FOLLOW_BOT_PREDICT_DISTANCE;
                    float const maxSeconds = formationPet ? 1.2f : FOLLOW_BOT_PREDICT_MAX_SECONDS;
                    float const aheadSeconds = std::clamp(predictDist / targetSpeed,
                        FOLLOW_BOT_PREDICT_MIN_SECONDS, maxSeconds);
                    x += velocityX * aheadSeconds;
                    y += velocityY * aheadSeconds;
                    z += velocityZ * aheadSeconds;
                    predictedRepathDist = formationPet ? targetSpeed * 0.45f : targetSpeed * aheadSeconds + 1.5f;
                    predicted = true;
                }
            }

            // pets are allowed to "cheat" on pathfinding when following their master
            bool allowShortcut = false;
            if (Pet* oPet = owner->ToPet())
            {
                if (target->GetGUID() == oPet->GetOwnerGUID())
                    allowShortcut = true;
            }

            bool success = _path->CalculatePath(x, y, z, allowShortcut);
            if ((!success || (_path->GetPathType() & PATHFIND_NOPATH)) && predicted)
            {
                // A straight prediction can cut across a corner or end a yard inside geometry. Keep
                // the follow alive with the unpredicated anchor; the next launch estimates again.
                x = baseX;
                y = baseY;
                z = baseZ;
                success = _path->CalculatePath(x, y, z, allowShortcut);
                predicted = false;
                predictedRepathDist = 0.0f;
            }
            if (!success || (_path->GetPathType() & PATHFIND_NOPATH))
            {
                owner->StopMoving();
                return true;
            }

            owner->AddUnitState(UNIT_STATE_FOLLOW_MOVE);
            AddFlag(MOVEMENTGENERATOR_FLAG_INFORM_ENABLED);

            Movement::MoveSplineInit init(owner);
            init.MovebyPath(_path->GetPath());
            if (formationPet)
            {
                // Speed encoded through the spline duration, per the official capture (build 71139): MoveTime
                // clusters at ~1079 ms while repath gaps run 300-850 ms, so splines are always replaced
                // mid-flight and never complete - the client stays in its blending state and the locomotion
                // animation never restarts. Speed falls out of the duration: floored at the leader's speed in
                // formation, scaling with the length of the path back, capped at 2.6x (~24 y/s in the capture).
                // ISOLATION TEST: duration-encoded velocity disabled - splines run at the pet's normal unit
                // speed, the same constant speed every time. The theory under test: live has exactly two
                // speeds (leader pace and catch-up pace), nothing in between and nothing slower, and the
                // continuously varying spline velocity is what produces the jitter.
                if constexpr (FORMATION_DURATION_VELOCITY_ENABLED)
                {
                    bool const walking = !_ignoreTargetWalk && target->IsWalking();
                    float const baseSpeed = owner->GetSpeed(walking ? MOVE_WALK : MOVE_RUN);
                    auto pathPoints = _path->GetPath();
                    float pathLen = 0.0f;
                    if (!pathPoints.empty())
                    {
                        float px = owner->GetPositionX(), py = owner->GetPositionY(), pz = owner->GetPositionZ();
                        for (auto const& point : pathPoints)
                        {
                            float const dx = point.x - px, dy = point.y - py, dz = point.z - pz;
                            pathLen += std::sqrt(dx * dx + dy * dy + dz * dz);
                            px = point.x; py = point.y; pz = point.z;
                        }
                    }
                    init.SetVelocity(std::clamp(pathLen / FORMATION_SPLINE_SECONDS, 0.1f, baseSpeed * FORMATION_MAX_SPEED_MULT));
                }
                // Official sets this unverified bit on virtually every spline (capture: 0x91200000). It is the one
                // remaining wire difference from our pet splines - a candidate for the client's seamless-continuation
                // hint, i.e. blend the replacement instead of restarting the locomotion animation.
                init.SetSplineContinuation();
            }
            else
                init.SetFacing(target->GetOrientation());
            if (!_ignoreTargetWalk)
                init.SetWalk(target->IsWalking());
            if (init.Launch() > 0)
            {
                _settleFacingDone = false;
                _lastLaunchMs = GameTime::GetGameTimeMS();
                _targetVelocityX = predicted ? velocityX : 0.0f;
                _targetVelocityY = predicted ? velocityY : 0.0f;
                _targetVelocityZ = predicted ? velocityZ : 0.0f;
                _predictedRepathDist = predictedRepathDist;
            }
            else
            {
                _lastLaunchMs = 0;
                _targetVelocityX = _targetVelocityY = _targetVelocityZ = 0.0f;
                _predictedRepathDist = 0.0f;
            }
        }
    }
    return true;
}

void FollowMovementGenerator::Deactivate(Unit* owner)
{
    AddFlag(MOVEMENTGENERATOR_FLAG_DEACTIVATED);
    RemoveFlag(MOVEMENTGENERATOR_FLAG_TRANSITORY | MOVEMENTGENERATOR_FLAG_INFORM_ENABLED);
    owner->ClearUnitState(UNIT_STATE_FOLLOW_MOVE);
}

void FollowMovementGenerator::Finalize(Unit* owner, bool active, bool movementInform)
{
    AddFlag(MOVEMENTGENERATOR_FLAG_FINALIZED);
    if (active)
    {
        owner->ClearUnitState(UNIT_STATE_FOLLOW_MOVE);
        UpdatePetSpeed(owner);
        if (movementInform)
            SetScriptResult(MovementStopReason::Finished);
    }
}

void FollowMovementGenerator::UpdatePetSpeed(Unit* owner)
{
    if (Pet* oPet = owner->ToPet())
    {
        if (!GetTarget() || GetTarget()->GetGUID() == owner->GetOwnerGUID())
        {
            oPet->UpdateSpeed(MOVE_RUN);
            oPet->UpdateSpeed(MOVE_WALK);
            oPet->UpdateSpeed(MOVE_SWIM);
        }
    }
}
