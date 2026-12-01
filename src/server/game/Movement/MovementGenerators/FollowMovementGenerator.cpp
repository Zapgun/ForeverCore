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
// Hold a low-value re-path until this long after the running spline's declared duration has elapsed:
// re-paths are released just as the previous leg ends on the client, so the bot keeps stepping with
// only a beat between legs instead of standing half the time. The launch still lands inside
// MoveSplineInit's merge window (MERGE_DANGER_TAIL_MS) and is preceded by a stop packet — but a stop
// on a unit that just arrived is a soft boundary, not the mid-stride snap this is avoiding.
static constexpr uint32 FOLLOW_BOT_SETTLE_TAIL_MS = 100;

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

static bool PositionOkay(Unit* owner, Unit* target, float range, Optional<ChaseAngle> angle = {})
{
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
    _lastSplineSettleMs = 0;
    _targetVelocityX = _targetVelocityY = _targetVelocityZ = 0.0f;
    _predictedRepathDist = 0.0f;
    // Pets and guardians of a player are throttled too: MoveSplineInit sends them the same stop packet before every new spline
    // (PlayerSideUnit), so a pet re-pathing on every step of its bot owner (a monster spline moves the owner every map update) was
    // shown sliding in its run pose, as if hovering (Karrz, Ironforge 2026-10-26: a bot hunter's wolf).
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
        _lastSplineSettleMs = 0;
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
        if (HasFlag(MOVEMENTGENERATOR_FLAG_INFORM_ENABLED) && PositionOkay(owner, target, range, _angle))
        {
            RemoveFlag(MOVEMENTGENERATOR_FLAG_INFORM_ENABLED);
            _path = nullptr;
            owner->StopMoving();
            _lastTargetPosition.reset();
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
        if (predictionWrong)
            _lastSplineSettleMs = 0;    // the prediction this spline was built on is dead — re-path at once
        else if (_lastTargetPosition->GetExactDistSq(target->GetPosition()) < repathDist * repathDist)
            return true;
    }

    if (!_lastTargetPosition || _lastTargetPosition->GetExactDistSq(target->GetPosition()) > 0.0f)
    {
        // A re-path while the client may still be running the previous spline is preceded by a stop
        // packet that restarts the walk animation. Hold it until the merge window (launch + duration
        // + slack) has closed so the launch lands on an idle client; a leader that actually diverged
        // from prediction zeroed the settle time above and re-paths immediately, stop and all. The
        // hold must run before _lastTargetPosition is updated: that position is the prediction base.
        if (_throttleRepath && _lastSplineSettleMs && int32(GameTime::GetGameTimeMS() - _lastSplineSettleMs) < 0)
            return true;

        _lastTargetPosition = target->GetPosition();
        if (owner->HasUnitState(UNIT_STATE_FOLLOW_MOVE) || !PositionOkay(owner, target, range + FOLLOW_RANGE_TOLERANCE))
        {
            if (!_path)
                _path = std::make_unique<PathGenerator>(owner);

            float x, y, z;

            // select angle
            float tAngle;
            float const curAngle = target->GetRelativeAngle(owner);
            if (!_angle || _angle->IsAngleOkay(curAngle))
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

            target->GetNearPoint(owner, x, y, z, range, target->ToAbsoluteAngle(tAngle));
            float const baseX = x, baseY = y, baseZ = z;

            float velocityX = 0.0f, velocityY = 0.0f, velocityZ = 0.0f;
            float predictedRepathDist = 0.0f;
            bool predicted = false;
            if (_throttleRepath && EstimateTargetVelocity(target, velocityX, velocityY, velocityZ))
            {
                float const targetSpeed = std::sqrt(velocityX * velocityX + velocityY * velocityY + velocityZ * velocityZ);
                if (targetSpeed > 0.1f)
                {
                    float const aheadSeconds = std::clamp(FOLLOW_BOT_PREDICT_DISTANCE / targetSpeed,
                        FOLLOW_BOT_PREDICT_MIN_SECONDS, FOLLOW_BOT_PREDICT_MAX_SECONDS);
                    x += velocityX * aheadSeconds;
                    y += velocityY * aheadSeconds;
                    z += velocityZ * aheadSeconds;
                    predictedRepathDist = targetSpeed * aheadSeconds + 1.5f;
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
            if (!_ignoreTargetWalk)
                init.SetWalk(target->IsWalking());
            init.SetFacing(target->GetOrientation());
            int32 const splineDurationMs = init.Launch();
            if (splineDurationMs > 0)
            {
                _lastLaunchMs = GameTime::GetGameTimeMS();
                _lastSplineSettleMs = _lastLaunchMs + uint32(splineDurationMs) + FOLLOW_BOT_SETTLE_TAIL_MS;
                _targetVelocityX = predicted ? velocityX : 0.0f;
                _targetVelocityY = predicted ? velocityY : 0.0f;
                _targetVelocityZ = predicted ? velocityZ : 0.0f;
                _predictedRepathDist = predictedRepathDist;
            }
            else
            {
                _lastLaunchMs = 0;
                _lastSplineSettleMs = 0;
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
