/*
 * File: PhysicsEngineJoints.cpp
 *
 * The PhysicsEngine's joint & constraint implementation (connects SceneNodes with each other... or with the world)
 *
 * This file is part of Orka Engine - the game engine that stays out of your way
 *
 * Copyright (c) 2024-2026 Lucas G. (aka TheAllocator32)
 *
 * Licensed under the Apache License, Version 2.0.
 * See the LICENSE file in the project root for details.
 */

#ifndef ORKA_DISABLE_PHYSICS
#include "PhysicsEngine.hpp"
#include "../3d/SceneNode.hpp"
#include "../3d/SceneManager.hpp"
#include "../essentials/Logger.hpp"
#include <btBulletDynamicsCommon.h>
#include <BulletSoftBody/btSoftRigidDynamicsWorld.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#define BEGINLAMBDA PhysicsEngine::schedule([=]() {
#define ENDLAMBDA });

constexpr float xg_defaultSpringStiffness = 50.0f;
constexpr float xg_defaultSpringDamping = 1.0f;
constexpr float xg_universalMaxSecondAngle = SIMD_HALF_PI - 0.01f; // Bullet's universal joint goes gimbal-crazy at exactly 90 degrees
constexpr float xg_driveEpsilon = 1e-4f;

static btVector3 toBtVector(const vector3df& v) {
    return btVector3(v.x, v.y, v.z);
}

static const char* jointTypeName(JointType type) {
    switch (type) {
        case JT_FIXED: return "JT_FIXED";
        case JT_POINT: return "JT_POINT";
        case JT_HINGE: return "JT_HINGE";
        case JT_SLIDER: return "JT_SLIDER";
        case JT_CONE: return "JT_CONE";
        case JT_UNIVERSAL: return "JT_UNIVERSAL";
        case JT_SPRING: return "JT_SPRING";
        case JT_GEAR: return "JT_GEAR";
        case JT_WHEEL: return "JT_WHEEL";
    }
    return "JT_UNKNOWN";
}

static void warnJointUnsupported(Identifier joint, const PhysicsJoint& data, std::string_view function) {
    Logger::log(LET_WARN, "Orka, Physics Engine", std::string(function) + " is not supported by " + jointTypeName(data.type) + " joints (joint " + std::to_string(joint.getValue()) + "). Nice try though!");
}

// Wakes up both bodies of a joint (static bodies and the world stay asleep, as they should)
static void wakeJointBodies(PhysicsJoint& joint) {
    if (!joint.constraint) return;
    joint.constraint->getRigidBodyA().activate();
    joint.constraint->getRigidBodyB().activate();
}

// Builds a right-handed basis whose primaryIndex column (0 = X, 2 = Z) is primary and whose next column is secondary
static btMatrix3x3 buildJointBasis(const btVector3& primary, const btVector3& secondary, int primaryIndex) {
    btVector3 x, y, z;
    if (primaryIndex == 2) {
        z = primary;
        x = secondary;
        y = z.cross(x);
    } else {
        x = primary;
        y = secondary;
        z = x.cross(y);
    }
    return btMatrix3x3(x.x(), y.x(), z.x(), x.y(), y.y(), z.y(), x.z(), y.z(), z.z());
}

// Turns (twist around X, swing around Y, swing around Z) in radians into a quaternion (swing * twist)
static btQuaternion swingTwistToQuaternion(const btVector3& rotation) {
    const btQuaternion twist(btVector3(1, 0, 0), rotation.x());
    const float swingAngle = std::sqrt(rotation.y() * rotation.y() + rotation.z() * rotation.z());
    if (swingAngle < xg_driveEpsilon) return twist;
    const btQuaternion swing(btVector3(0, rotation.y() / swingAngle, rotation.z() / swingAngle), swingAngle);
    return swing * twist;
}

// Splits a quaternion into (twist around X, swing around Y, swing around Z) in radians. Inverse of swingTwistToQuaternion
static btVector3 quaternionToSwingTwist(btQuaternion q) {
    if (q.w() < 0.0f) q = -q;
    btQuaternion twist = btQuaternion::getIdentity();
    const float twistLength = std::sqrt(q.w() * q.w() + q.x() * q.x());
    if (twistLength > xg_driveEpsilon) twist = btQuaternion(q.x() / twistLength, 0, 0, q.w() / twistLength);
    const btQuaternion swing = q * twist.inverse();
    btVector3 result(2.0f * std::atan2(twist.x(), twist.w()), 0, 0);
    const float swingSin = std::sqrt(swing.y() * swing.y() + swing.z() * swing.z());
    if (swingSin > xg_driveEpsilon) {
        const float swingAngle = 2.0f * std::atan2(swingSin, swing.w());
        result.setY(swing.y() / swingSin * swingAngle);
        result.setZ(swing.z() / swingSin * swingAngle);
    }
    return result;
}

// Returns true for joints whose getJointPosition is an angle
static bool isAngularPosition(JointType type) {
    return type == JT_HINGE || type == JT_WHEEL;
}

// Reads the current position of a single-axis joint in Bullet units (radians or units). Returns false if unsupported
static bool getJointPositionRaw(PhysicsJoint& joint, float& position) {
    switch (joint.type) {
        case JT_HINGE:
            position = static_cast<btHingeConstraint*>(joint.constraint)->getHingeAngle();
            return true;
        case JT_SLIDER: {
            auto* slider = static_cast<btSliderConstraint*>(joint.constraint);
            slider->calculateTransforms(slider->getRigidBodyA().getCenterOfMassTransform(), slider->getRigidBodyB().getCenterOfMassTransform());
            position = (slider->getCalculatedTransformA().inverse() * slider->getCalculatedTransformB()).getOrigin().x();
            return true;
        }
        case JT_SPRING: {
            auto* spring = static_cast<btGeneric6DofSpring2Constraint*>(joint.constraint);
            spring->calculateTransforms();
            position = spring->getRelativePivotPosition(0);
            return true;
        }
        case JT_WHEEL: {
            auto* wheel = static_cast<btHinge2Constraint*>(joint.constraint);
            wheel->calculateTransforms();
            position = wheel->getAngle1();
            return true;
        }
        default:
            return false;
    }
}

// Reads the current rotation of a multi-axis joint in radians (same layout as setJointTarget). Returns false if unsupported
static bool getJointRotationRaw(PhysicsJoint& joint, btVector3& rotation) {
    switch (joint.type) {
        case JT_CONE: {
            auto* cone = static_cast<btConeTwistConstraint*>(joint.constraint);
            const btQuaternion frameA = (cone->getRigidBodyA().getCenterOfMassTransform() * cone->getAFrame()).getRotation();
            const btQuaternion frameB = (cone->getRigidBodyB().getCenterOfMassTransform() * cone->getBFrame()).getRotation();
            rotation = quaternionToSwingTwist(frameA.inverse() * frameB);
            return true;
        }
        case JT_UNIVERSAL: {
            auto* universal = static_cast<btUniversalConstraint*>(joint.constraint);
            universal->calculateTransforms();
            rotation = btVector3(universal->getAngle(2), universal->getAngle(1), 0); // Bullet: axis = frame Z, second axis = frame Y
            return true;
        }
        default:
            return false;
    }
}

// Switches off the native Bullet motors that neither motor nor target use anymore
static void disableUnusedJointDrives(PhysicsJoint& joint) {
    const bool motorOn = joint.motorMaxForce > 0.0f;
    const bool targetOn = joint.targetMaxForce > 0.0f;
    switch (joint.type) {
        case JT_HINGE:
            if (!motorOn && !targetOn) static_cast<btHingeConstraint*>(joint.constraint)->enableMotor(false);
            break;
        case JT_SLIDER:
            if (!motorOn && !targetOn) static_cast<btSliderConstraint*>(joint.constraint)->setPoweredLinMotor(false);
            break;
        case JT_WHEEL: {
            auto* wheel = static_cast<btHinge2Constraint*>(joint.constraint);
            if (!motorOn) wheel->enableMotor(3, false);
            if (!targetOn) wheel->enableMotor(5, false);
            break;
        }
        case JT_UNIVERSAL:
            if (!targetOn) {
                auto* universal = static_cast<btUniversalConstraint*>(joint.constraint);
                universal->getRotationalLimitMotor(1)->m_enableMotor = false;
                universal->getRotationalLimitMotor(2)->m_enableMotor = false;
            }
            break;
        case JT_CONE:
            if (!targetOn) static_cast<btConeTwistConstraint*>(joint.constraint)->enableMotor(false);
            break;
        default:
            break;
    }
}

// Feeds motor velocities and target (servo) corrections into Bullet. Called every substep
static void driveJoint(PhysicsJoint& joint, float timeStep) {
    if (!joint.constraint || !joint.enabled || joint.broken || timeStep <= 0.0f) return;
    const bool motorOn = joint.motorMaxForce > 0.0f;
    const bool targetOn = joint.targetMaxForce > 0.0f;
    if (!motorOn && !targetOn) return;
    bool moving = motorOn && joint.motorVelocity != 0.0f;

    switch (joint.type) {
        case JT_HINGE: {
            auto* hinge = static_cast<btHingeConstraint*>(joint.constraint);
            float velocity = joint.motorVelocity * SIMD_RADS_PER_DEG;
            float maxForce = joint.motorMaxForce;
            if (targetOn) {
                float error = joint.target.x * SIMD_RADS_PER_DEG - hinge->getHingeAngle();
                if (!hinge->hasLimit()) error = btNormalizeAngle(error); // Free hinges take the short way around
                velocity = error / timeStep;
                maxForce = joint.targetMaxForce;
                moving = std::abs(error) > xg_driveEpsilon;
            }
            hinge->enableAngularMotor(true, velocity, maxForce * timeStep); // Bullet wants an impulse here
            break;
        }
        case JT_SLIDER: {
            auto* slider = static_cast<btSliderConstraint*>(joint.constraint);
            float velocity = joint.motorVelocity;
            float maxForce = joint.motorMaxForce;
            float position = 0.0f;
            if (targetOn && getJointPositionRaw(joint, position)) {
                const float error = joint.target.x - position;
                velocity = error / timeStep;
                maxForce = joint.targetMaxForce;
                moving = std::abs(error) > xg_driveEpsilon;
            }
            slider->setPoweredLinMotor(true);
            slider->setTargetLinMotorVelocity(velocity);
            slider->setMaxLinMotorForce(maxForce);
            break;
        }
        case JT_WHEEL: {
            auto* wheel = static_cast<btHinge2Constraint*>(joint.constraint);
            if (motorOn) { // Axle
                wheel->enableMotor(3, true);
                wheel->setTargetVelocity(3, joint.motorVelocity * SIMD_RADS_PER_DEG);
                wheel->setMaxMotorForce(3, joint.motorMaxForce);
            }
            float steering = 0.0f;
            if (targetOn && getJointPositionRaw(joint, steering)) { // Steering
                const float error = joint.target.x * SIMD_RADS_PER_DEG - steering;
                wheel->enableMotor(5, true);
                wheel->setTargetVelocity(5, error / timeStep);
                wheel->setMaxMotorForce(5, joint.targetMaxForce);
                moving = moving || std::abs(error) > xg_driveEpsilon;
            }
            break;
        }
        case JT_UNIVERSAL: {
            auto* universal = static_cast<btUniversalConstraint*>(joint.constraint);
            btVector3 rotation;
            if (!targetOn || !getJointRotationRaw(joint, rotation)) break;
            const float errorX = joint.target.x * SIMD_RADS_PER_DEG - rotation.x();
            const float errorY = joint.target.y * SIMD_RADS_PER_DEG - rotation.y();
            btRotationalLimitMotor* motorX = universal->getRotationalLimitMotor(2);
            btRotationalLimitMotor* motorY = universal->getRotationalLimitMotor(1);
            motorX->m_enableMotor = true;
            motorX->m_targetVelocity = errorX / timeStep;
            motorX->m_maxMotorForce = joint.targetMaxForce;
            motorY->m_enableMotor = true;
            motorY->m_targetVelocity = errorY / timeStep;
            motorY->m_maxMotorForce = joint.targetMaxForce;
            moving = std::abs(errorX) > xg_driveEpsilon || std::abs(errorY) > xg_driveEpsilon;
            break;
        }
        case JT_CONE: {
            auto* cone = static_cast<btConeTwistConstraint*>(joint.constraint);
            if (!targetOn) break;
            const btVector3 targetRadians = toBtVector(joint.target) * SIMD_RADS_PER_DEG;
            cone->enableMotor(true);
            cone->setMaxMotorImpulse(joint.targetMaxForce * timeStep); // Impulse again
            cone->setMotorTargetInConstraintSpace(swingTwistToQuaternion(targetRadians).inverse()); // Bullet wants A relative to B
            btVector3 rotation;
            if (getJointRotationRaw(joint, rotation)) moving = (targetRadians - rotation).length() > xg_driveEpsilon;
            break;
        }
        default:
            break;
    }
    if (moving) wakeJointBodies(joint);
}

static bool parseJointType(std::string name, JointType& type) {
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (name == "fixed") type = JT_FIXED;
    else if (name == "point") type = JT_POINT;
    else if (name == "hinge") type = JT_HINGE;
    else if (name == "slider") type = JT_SLIDER;
    else if (name == "cone") type = JT_CONE;
    else if (name == "universal") type = JT_UNIVERSAL;
    else if (name == "spring") type = JT_SPRING;
    else if (name == "gear") type = JT_GEAR;
    else if (name == "wheel") type = JT_WHEEL;
    else return false;
    return true;
}

// Returns true if a scalar or list setting exists
static bool hasJointSetting(const WhaleMLFile& settings, std::string_view key) {
    if (settings.hasKey(key)) return true;
    try {
        return !settings.getValues(key).empty();
    } catch (...) {
        return false;
    }
}

void PhysicsEngine::createJointNoLock(Identifier joint, JointType type, Identifier nodeA, vector3df anchorA, Identifier nodeB, vector3df anchorB, vector3df axis, bool collideConnected) {
    const std::string jointName = "joint " + std::to_string(joint.getValue());
    if (!sm_world) {
        Logger::log(LET_ERROR, "Orka, Physics Engine", "Cannot create " + jointName + ": physics world not initialized yet.");
        return;
    }

    // Careful: btRigidBody::upcast does not like nullptr
    btCollisionObject* objectA = getBodyNoLock(nodeA);
    btRigidBody* bodyA = objectA ? btRigidBody::upcast(objectA) : nullptr;
    if (!bodyA) {
        Logger::log(LET_WARN, "Orka, Physics Engine", "Cannot create " + jointName + ": SceneNode " + std::to_string(nodeA.getValue()) + " has no rigid body (joints only work with rigid bodies).");
        return;
    }
    const bool toWorld = nodeB == Identifier::INVALID;
    btRigidBody* bodyB = nullptr;
    if (!toWorld) {
        btCollisionObject* objectB = getBodyNoLock(nodeB);
        bodyB = objectB ? btRigidBody::upcast(objectB) : nullptr;
        if (!bodyB) {
            Logger::log(LET_WARN, "Orka, Physics Engine", "Cannot create " + jointName + ": SceneNode " + std::to_string(nodeB.getValue()) + " has no rigid body (joints only work with rigid bodies).");
            return;
        }
    }
    if (bodyA == bodyB) {
        Logger::log(LET_WARN, "Orka, Physics Engine", "Cannot create " + jointName + ": connecting a SceneNode with itself is a philosophical problem, not a physical one.");
        return;
    }
    if (toWorld && (type == JT_GEAR || type == JT_WHEEL)) {
        Logger::log(LET_WARN, "Orka, Physics Engine", "Cannot create " + jointName + ": " + jointTypeName(type) + " needs two SceneNodes and cannot be attached to the world.");
        return;
    }

    // Anchors are given in unscaled model space, bodies live in scaled space
    vector3df scaleA(1.0f), scaleB(1.0f);
    auto sceneNodes = SceneManager::sm_sceneNodes.get();
    auto itA = sceneNodes->find(nodeA);
    if (itA != sceneNodes->end() && itA->second) scaleA = itA->second->getScale();
    if (!toWorld) {
        auto itB = sceneNodes->find(nodeB);
        if (itB != sceneNodes->end() && itB->second) scaleB = itB->second->getScale();
    }
    sceneNodes.unlock();

    btVector3 pivotA = toBtVector(anchorA * scaleA);
    btVector3 pivotB = toBtVector(anchorB * scaleB);
    btVector3 axisA = toBtVector(axis);
    if (axisA.length2() < xg_driveEpsilon) {
        Logger::log(LET_WARN, "Orka, Physics Engine", jointName + ": axis is a zero vector, using (0, 1, 0) instead.");
        axisA = btVector3(0, 1, 0);
    }
    axisA.normalize();

    // From here on A and B are Bullet's bodies. Attached to the world, the world becomes A and the node becomes B,
    // so positive angles/positions always mean "the node moves right-handed around its axis"
    if (toWorld) {
        const btTransform trNode = bodyA->getCenterOfMassTransform();
        pivotB = pivotA;
        pivotA = trNode * pivotB;           // World anchor (anchorB is ignored)
        axisA = trNode.getBasis() * axisA;  // World axis
        bodyB = bodyA;
        bodyA = &btTypedConstraint::getFixedBody();
    }
    const btTransform trA = bodyA->getCenterOfMassTransform();
    const btTransform trB = bodyB->getCenterOfMassTransform();

    // Second axis: bone x axis, where bone = anchor A -> center of B. For limbs this is the lift axis (positive rotation tilts the bone towards axis)
    btVector3 secondA = (trA.inverse() * trB.getOrigin() - pivotA).cross(axisA);
    if (secondA.length2() < xg_driveEpsilon) {
        btVector3 unused;
        btPlaneSpace1(axisA, secondA, unused);
    }
    secondA.normalize();

    // Bullet's hinge, universal and hinge2 measure their angles left-handed around the frame axis.
    // Handing them the negated axis makes limits, motors, targets and positions right-handed around the axis the user passed
    const btVector3 bulletAxisA = -axisA;
    const btVector3 bulletSecondA = -secondA;

    // Frames for Bullet's native constraints. Frame B matches frame A at creation, so the current pose is "zero"
    auto makeFrames = [&](const btVector3& primaryAxis, int primaryIndex, btTransform& frameA, btTransform& frameB) {
        frameA.setBasis(buildJointBasis(primaryAxis, secondA, primaryIndex));
        frameA.setOrigin(pivotA);
        frameB.setBasis(trB.getBasis().transpose() * trA.getBasis() * frameA.getBasis());
        frameB.setOrigin(pivotB);
    };

    btTypedConstraint* constraint = nullptr;
    btTransform frameA, frameB;
    switch (type) {
        case JT_FIXED:
            makeFrames(axisA, 0, frameA, frameB);
            constraint = new btFixedConstraint(*bodyA, *bodyB, frameA, frameB);
            break;
        case JT_POINT:
            constraint = new btPoint2PointConstraint(*bodyA, *bodyB, pivotA, pivotB);
            break;
        case JT_HINGE:
            makeFrames(bulletAxisA, 2, frameA, frameB); // Bullet hinges rotate around Z
            constraint = new btHingeConstraint(*bodyA, *bodyB, frameA, frameB);
            break;
        case JT_SLIDER:
            makeFrames(axisA, 0, frameA, frameB); // Bullet sliders slide along X
            constraint = new btSliderConstraint(*bodyA, *bodyB, frameA, frameB, true);
            break;
        case JT_CONE:
            makeFrames(axisA, 0, frameA, frameB); // Bullet cones twist around X (angles are measured by us, right-handed)
            constraint = new btConeTwistConstraint(*bodyA, *bodyB, frameA, frameB);
            break;
        case JT_UNIVERSAL: {
            const btVector3 anchorWorld = trA * pivotA;
            const btVector3 axisWorld = trA.getBasis() * bulletAxisA;
            const btVector3 secondWorld = trA.getBasis() * bulletSecondA;
            auto* universal = new btUniversalConstraint(*bodyA, *bodyB, anchorWorld, axisWorld, secondWorld);
            frameA = universal->getFrameOffsetA();
            frameB = universal->getFrameOffsetB();
            frameB.setOrigin(pivotB); // Pull B's anchor to A's anchor like every other joint does
            universal->setFrames(frameA, frameB);
            constraint = universal;
            break;
        }
        case JT_SPRING: {
            makeFrames(axisA, 0, frameA, frameB);
            auto* spring = new btGeneric6DofSpring2Constraint(*bodyA, *bodyB, frameA, frameB);
            spring->setLimit(0, 1.0f, -1.0f); // Free along axis...
            for (int i = 1; i < 6; ++i) spring->setLimit(i, 0.0f, 0.0f); // ...and locked everywhere else
            spring->enableSpring(0, true);
            spring->setStiffness(0, xg_defaultSpringStiffness);
            spring->setDamping(0, xg_defaultSpringDamping);
            spring->setEquilibriumPoint(); // Rest length = distance at creation
            constraint = spring;
            break;
        }
        case JT_GEAR: {
            const btVector3 axisB = trB.getBasis().transpose() * (trA.getBasis() * axisA);
            constraint = new btGearConstraint(*bodyA, *bodyB, axisA, axisB, 1.0f);
            break;
        }
        case JT_WHEEL: {
            const btVector3 upA(0, 1, 0);
            btVector3 axleA = axisA - upA * axisA.dot(upA);
            if (axleA.length2() < xg_driveEpsilon) {
                Logger::log(LET_WARN, "Orka, Physics Engine", "Cannot create " + jointName + ": the wheel axle (axis) cannot point along the chassis' local Y. Wheels spinning around the steering axis are called carousels.");
                return;
            }
            axleA.normalize();
            btVector3 anchorWorld = trA * pivotA;
            btVector3 steeringWorld = trA.getBasis() * -upA;
            btVector3 axleWorld = trA.getBasis() * -axleA;
            auto* wheel = new btHinge2Constraint(*bodyA, *bodyB, anchorWorld, steeringWorld, axleWorld);
            frameA = wheel->getFrameOffsetA();
            frameB = wheel->getFrameOffsetB();
            frameB.setOrigin(pivotB);
            wheel->setFrames(frameA, frameB);
            wheel->setEquilibriumPoint();
            constraint = wheel;
            break;
        }
    }

    if (!constraint) {
        Logger::log(LET_ERROR, "Orka, Physics Engine", "Cannot create " + jointName + ": unknown joint type.");
        return;
    }

    // Needed for getJointAppliedImpulse. (getAppliedImpulse() only remembers the last solver row, which is useless for multi-row joints)
    PhysicsJoint data;
    data.feedback = std::make_shared<btJointFeedback>();
    constraint->setJointFeedback(data.feedback.get());
    constraint->enableFeedback(true);
    sm_world->addConstraint(constraint, !collideConnected);

    data.constraint = constraint;
    data.type = type;
    data.nodeA = nodeA;
    data.nodeB = toWorld ? Identifier(Identifier::INVALID) : nodeB;
    wakeJointBodies(data);
    sm_joints[joint] = std::move(data);
}

PhysicsJoint* PhysicsEngine::getJointNoLock(Identifier joint, std::string_view caller) {
    auto it = sm_joints.find(joint);
    if (it == sm_joints.end() || !it->second.constraint) {
        Logger::log(LET_WARN, "Orka, Physics Engine", std::string(caller) + ": joint " + std::to_string(joint.getValue()) + " does not exist (anymore?).");
        return nullptr;
    }
    return &it->second;
}

void PhysicsEngine::deleteJointNoLock(PhysicsJoint& joint) {
    if (!joint.constraint) return;
    if (sm_world) sm_world->removeConstraint(joint.constraint);
    delete joint.constraint;
    joint.constraint = nullptr;
}

void PhysicsEngine::removeJointsOfSceneNodeNoLock(Identifier sceneNode) {
    for (auto it = sm_joints.begin(); it != sm_joints.end(); ) {
        if (it->second.nodeA == sceneNode || it->second.nodeB == sceneNode) {
            deleteJointNoLock(it->second);
            it = sm_joints.erase(it);
        } else {
            ++it;
        }
    }
}

void PhysicsEngine::removeAllJointsNoLock() {
    for (auto& [id, joint] : sm_joints) deleteJointNoLock(joint);
    sm_joints.clear();
}

void PhysicsEngine::checkBrokenJointsNoLock() {
    // Callbacks are collected first, so they may safely remove joints
    std::vector<std::pair<Identifier, std::function<void(Identifier)>>> brokenJoints;
    for (auto& [id, joint] : sm_joints) {
        if (!joint.constraint || !joint.enabled || joint.broken || joint.constraint->isEnabled()) continue;
        joint.broken = true; // Bullet disabled it because the break threshold was exceeded
        if (joint.onBreak) brokenJoints.emplace_back(id, joint.onBreak);
    }
    for (auto& [id, callback] : brokenJoints) callback(id);
}

void PhysicsEngine::jointPreTick(btDynamicsWorld*, float timeStep) {
    for (auto& [id, joint] : sm_joints) driveJoint(joint, timeStep);
}

Identifier PhysicsEngine::addJoint(JointType type, Identifier nodeA, vector3df anchorA, Identifier nodeB, vector3df anchorB, vector3df axis, bool collideConnected) {
    const Identifier joint = sm_jointIDCounter.fetch_add(1, std::memory_order_relaxed);
    BEGINLAMBDA
    createJointNoLock(joint, type, nodeA, anchorA, nodeB, anchorB, axis, collideConnected);
    ENDLAMBDA
    return joint;
}

Identifier PhysicsEngine::addJoint(Identifier nodeA, vector3df anchorA, Identifier nodeB, vector3df anchorB, std::string settingsFile) {
    if (settingsFile.empty()) {
        Logger::log(LET_ERROR, "Orka, Physics Engine", "Cannot add joint: no joint settings file given.");
        return Identifier::INVALID;
    }
    WhaleMLFile settings;
    settings.load(settingsFile);
    if (!settings.isValid()) {
        Logger::log(LET_ERROR, "Orka, Physics Engine", "Cannot add joint: failed to load joint settings '" + settingsFile + "'.");
        return Identifier::INVALID;
    }
    return addJoint(nodeA, anchorA, nodeB, anchorB, settings);
}

Identifier PhysicsEngine::addJoint(Identifier nodeA, vector3df anchorA, Identifier nodeB, vector3df anchorB, WhaleMLFile& settings) {
    JointType type;
    const std::string typeName = settings.string("type", "");
    if (!parseJointType(typeName, type)) {
        Logger::log(LET_ERROR, "Orka, Physics Engine", "Cannot add joint: unknown or missing joint type '" + typeName + "' (fixed, point, hinge, slider, cone, universal, spring, gear, wheel).");
        return Identifier::INVALID;
    }

    const Identifier joint = addJoint(type, nodeA, anchorA, nodeB, anchorB, settings.vector3d("axis", vector3df(0, 1, 0)), settings.boolean("collide_connected", false));

    // Everything below is scheduled after the creation, so it applies to the fresh joint
    if (type == JT_CONE) {
        const bool hasSwing = hasJointSetting(settings, "limits.swing");
        const bool hasTwist = hasJointSetting(settings, "limits.twist");
        if (hasSwing && hasTwist)
            setJointLimits(joint, settings.floating("limits.swing"), settings.floating("limits.twist"));
        else if (hasSwing || hasTwist)
            Logger::log(LET_WARN, "Orka, Physics Engine", "Cone joint settings need both limits.swing and limits.twist. Ignoring limits.");
    } else if (hasJointSetting(settings, "limits.lower") || hasJointSetting(settings, "limits.upper")) {
        setJointLimits(joint, settings.floating("limits.lower", 0.0f), settings.floating("limits.upper", 0.0f));
    }
    if (hasJointSetting(settings, "motor.velocity") || hasJointSetting(settings, "motor.max_force"))
        setJointMotor(joint, settings.floating("motor.velocity", 0.0f), settings.floating("motor.max_force", 0.0f));
    if (hasJointSetting(settings, "target.position") || hasJointSetting(settings, "target.max_force")) {
        const float maxForce = settings.floating("target.max_force", 0.0f);
        if (type == JT_CONE || type == JT_UNIVERSAL)
            setJointTarget(joint, settings.vector3d("target.position", vector3df(0.0f)), maxForce);
        else
            setJointTarget(joint, settings.floating("target.position", 0.0f), maxForce);
    }
    if (hasJointSetting(settings, "spring.stiffness") || hasJointSetting(settings, "spring.damping"))
        setJointSpring(joint, settings.floating("spring.stiffness", xg_defaultSpringStiffness), settings.floating("spring.damping", xg_defaultSpringDamping));
    if (hasJointSetting(settings, "ratio"))
        setJointRatio(joint, settings.floating("ratio", 1.0f));
    if (hasJointSetting(settings, "break_threshold"))
        setJointBreakThreshold(joint, settings.floating("break_threshold", 0.0f));
    return joint;
}

void PhysicsEngine::removeJoint(Identifier joint) {
    BEGINLAMBDA
    auto it = sm_joints.find(joint);
    if (it == sm_joints.end()) return;
    deleteJointNoLock(it->second);
    sm_joints.erase(it);
    ENDLAMBDA
}

void PhysicsEngine::clearJoints() {
    BEGINLAMBDA
    removeAllJointsNoLock();
    ENDLAMBDA
}

void PhysicsEngine::setJointEnabled(Identifier joint, bool enabled) {
    BEGINLAMBDA
    PhysicsJoint* data = getJointNoLock(joint, "setJointEnabled");
    if (!data) return;
    data->enabled = enabled;
    if (enabled) data->broken = false; // Repaired! Duct tape is a wonderful thing
    data->constraint->setEnabled(enabled);
    wakeJointBodies(*data);
    ENDLAMBDA
}

void PhysicsEngine::setJointLimits(Identifier joint, float lower, float upper) {
    BEGINLAMBDA
    PhysicsJoint* data = getJointNoLock(joint, "setJointLimits");
    if (!data) return;
    const float lowerRadians = lower * SIMD_RADS_PER_DEG;
    const float upperRadians = upper * SIMD_RADS_PER_DEG;
    switch (data->type) {
        case JT_HINGE:
            static_cast<btHingeConstraint*>(data->constraint)->setLimit(lowerRadians, upperRadians);
            break;
        case JT_SLIDER: {
            auto* slider = static_cast<btSliderConstraint*>(data->constraint);
            slider->setLowerLinLimit(lower);
            slider->setUpperLinLimit(upper);
            break;
        }
        case JT_CONE: // (swing, twist)
            static_cast<btConeTwistConstraint*>(data->constraint)->setLimit(lowerRadians, lowerRadians, upperRadians);
            break;
        case JT_UNIVERSAL: {
            auto* universal = static_cast<btUniversalConstraint*>(data->constraint);
            // Frame Z = axis (any range), frame Y = second axis (must stay inside +-90 degrees)
            if (lowerRadians > upperRadians) {
                universal->setAngularLowerLimit(btVector3(0, -xg_universalMaxSecondAngle, 1.0f));
                universal->setAngularUpperLimit(btVector3(0, xg_universalMaxSecondAngle, -1.0f));
            } else {
                universal->setAngularLowerLimit(btVector3(0, std::max(lowerRadians, -xg_universalMaxSecondAngle), lowerRadians));
                universal->setAngularUpperLimit(btVector3(0, std::min(upperRadians, xg_universalMaxSecondAngle), upperRadians));
            }
            break;
        }
        case JT_SPRING:
            static_cast<btGeneric6DofSpring2Constraint*>(data->constraint)->setLimit(0, lower, upper);
            break;
        case JT_WHEEL:
            static_cast<btHinge2Constraint*>(data->constraint)->setLimit(5, lowerRadians, upperRadians);
            break;
        default:
            warnJointUnsupported(joint, *data, "setJointLimits");
            return;
    }
    wakeJointBodies(*data);
    ENDLAMBDA
}

void PhysicsEngine::setJointMotor(Identifier joint, float targetVelocity, float maxForce) {
    BEGINLAMBDA
    PhysicsJoint* data = getJointNoLock(joint, "setJointMotor");
    if (!data) return;
    if (data->type != JT_HINGE && data->type != JT_SLIDER && data->type != JT_WHEEL) {
        warnJointUnsupported(joint, *data, "setJointMotor");
        return;
    }
    if (data->type != JT_WHEEL) data->targetMaxForce = 0.0f; // Motor and target share the same axis here, the newest one wins
    data->motorVelocity = targetVelocity;
    data->motorMaxForce = std::max(0.0f, maxForce);
    disableUnusedJointDrives(*data);
    wakeJointBodies(*data);
    ENDLAMBDA
}

void PhysicsEngine::setJointTarget(Identifier joint, float target, float maxForce) {
    BEGINLAMBDA
    PhysicsJoint* data = getJointNoLock(joint, "setJointTarget");
    if (!data) return;
    if (data->type != JT_HINGE && data->type != JT_SLIDER && data->type != JT_WHEEL) {
        warnJointUnsupported(joint, *data, "setJointTarget(float)");
        return;
    }
    if (data->type != JT_WHEEL) data->motorMaxForce = 0.0f; // Motor and target share the same axis here, the newest one wins
    data->target = vector3df(target, 0.0f, 0.0f);
    data->targetMaxForce = std::max(0.0f, maxForce);
    disableUnusedJointDrives(*data);
    wakeJointBodies(*data);
    ENDLAMBDA
}

void PhysicsEngine::setJointTarget(Identifier joint, vector3df target, float maxForce) {
    BEGINLAMBDA
    PhysicsJoint* data = getJointNoLock(joint, "setJointTarget");
    if (!data) return;
    if (data->type != JT_CONE && data->type != JT_UNIVERSAL) {
        warnJointUnsupported(joint, *data, "setJointTarget(vector3df)");
        return;
    }
    data->target = target;
    data->targetMaxForce = std::max(0.0f, maxForce);
    disableUnusedJointDrives(*data);
    wakeJointBodies(*data);
    ENDLAMBDA
}

void PhysicsEngine::setJointSpring(Identifier joint, float stiffness, float damping) {
    BEGINLAMBDA
    PhysicsJoint* data = getJointNoLock(joint, "setJointSpring");
    if (!data) return;
    int index = 0;
    if (data->type == JT_SPRING) index = 0;         // Along axis
    else if (data->type == JT_WHEEL) index = 2;     // Suspension (Bullet's hinge2 uses linear Z)
    else {
        warnJointUnsupported(joint, *data, "setJointSpring");
        return;
    }
    auto* spring = static_cast<btGeneric6DofSpring2Constraint*>(data->constraint); // btHinge2Constraint is one as well
    spring->enableSpring(index, stiffness > 0.0f);
    if (stiffness > 0.0f) {
        spring->setStiffness(index, stiffness);
        spring->setDamping(index, damping);
    }
    wakeJointBodies(*data);
    ENDLAMBDA
}

void PhysicsEngine::setJointRatio(Identifier joint, float ratio) {
    BEGINLAMBDA
    PhysicsJoint* data = getJointNoLock(joint, "setJointRatio");
    if (!data) return;
    if (data->type != JT_GEAR) {
        warnJointUnsupported(joint, *data, "setJointRatio");
        return;
    }
    static_cast<btGearConstraint*>(data->constraint)->setRatio(ratio);
    wakeJointBodies(*data);
    ENDLAMBDA
}

void PhysicsEngine::setJointBreakThreshold(Identifier joint, float threshold, std::function<void(Identifier joint)> onBreak) {
    BEGINLAMBDA
    PhysicsJoint* data = getJointNoLock(joint, "setJointBreakThreshold");
    if (!data) return;
    data->constraint->setBreakingImpulseThreshold(threshold > 0.0f ? threshold : SIMD_INFINITY);
    data->onBreak = onBreak;
    ENDLAMBDA
}

bool PhysicsEngine::isJointBroken(Identifier joint) {
    bool broken = false;
    scheduleBlocking([joint, &broken]() {
        auto it = sm_joints.find(joint);
        if (it != sm_joints.end()) broken = it->second.broken;
    });
    return broken;
}

float PhysicsEngine::getJointPosition(Identifier joint) {
    float position = 0.0f;
    scheduleBlocking([joint, &position]() {
        PhysicsJoint* data = getJointNoLock(joint, "getJointPosition");
        if (!data) return;
        if (!getJointPositionRaw(*data, position)) {
            warnJointUnsupported(joint, *data, "getJointPosition");
            return;
        }
        if (isAngularPosition(data->type)) position *= SIMD_DEGS_PER_RAD;
    });
    return position;
}

vector3df PhysicsEngine::getJointRotation(Identifier joint) {
    vector3df rotation(0.0f);
    scheduleBlocking([joint, &rotation]() {
        PhysicsJoint* data = getJointNoLock(joint, "getJointRotation");
        if (!data) return;
        btVector3 rotationRadians;
        if (!getJointRotationRaw(*data, rotationRadians)) {
            warnJointUnsupported(joint, *data, "getJointRotation");
            return;
        }
        rotationRadians *= SIMD_DEGS_PER_RAD;
        rotation = vector3df(rotationRadians.x(), rotationRadians.y(), rotationRadians.z());
    });
    return rotation;
}

float PhysicsEngine::getJointAppliedImpulse(Identifier joint) {
    float impulse = 0.0f;
    scheduleBlocking([joint, &impulse]() {
        PhysicsJoint* data = getJointNoLock(joint, "getJointAppliedImpulse");
        if (!data || !data->feedback || !data->enabled || data->broken) return; // Disabled joints keep stale feedback
        const float fixedStep = sm_simulationSpeed > 0 ? 1.0f / static_cast<float>(sm_simulationSpeed) : (1.0f / 60.0f);
        const float force = std::max(data->feedback->m_appliedForceBodyA.length(), data->feedback->m_appliedForceBodyB.length()); // One side may be the world
        impulse = force * fixedStep; // Bullet stores force = impulse / step
    });
    return impulse;
}

btTypedConstraint* PhysicsEngine::getJointConstraint(Identifier joint) {
    btTypedConstraint* constraint = nullptr;
    scheduleBlocking([joint, &constraint]() {
        PhysicsJoint* data = getJointNoLock(joint, "getJointConstraint");
        if (data) constraint = data->constraint;
    });
    return constraint;
}

#endif
