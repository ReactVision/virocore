//
//  VROPhysicsWorld.m
//  ViroRenderer
//
//  Copyright © 2017 Viro Media. All rights reserved.
//
//  Permission is hereby granted, free of charge, to any person obtaining
//  a copy of this software and associated documentation files (the
//  "Software"), to deal in the Software without restriction, including
//  without limitation the rights to use, copy, modify, merge, publish,
//  distribute, sublicense, and/or sell copies of the Software, and to
//  permit persons to whom the Software is furnished to do so, subject to
//  the following conditions:
//
//  The above copyright notice and this permission notice shall be included
//  in all copies or substantial portions of the Software.
//
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
//  EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
//  MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
//  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
//  CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
//  TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
//  SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

#include <map>
#include "VROPhysicsWorld.h"
#include "VROPhysicsBodyDelegate.h"
#include <btBulletDynamicsCommon.h>
#include "VROPhysicsContactResultCallback.h"
#include "VROPhysicsDebugDraw.h"
#include "VROTime.h"
#include <algorithm>

static const float kPhysicsStepTime = 1 / 60.f;
static const float kPhysicsMaxSteps = 10;

/*
 The first body that does not move by itself on a path, among those the path really goes into:
 one it only slides along would hold a body back on every bump.
 */
struct VROSurfaceSweep : public btCollisionWorld::ClosestConvexResultCallback {
    VROSurfaceSweep(const btCollisionObject *body, const btVector3 &from, const btVector3 &to, btScalar minDepth) :
        ClosestConvexResultCallback(from, to), _motion(to - from), _minDepth(minDepth) {
        m_collisionFilterGroup = body->getBroadphaseHandle()->m_collisionFilterGroup;
        m_collisionFilterMask = body->getBroadphaseHandle()->m_collisionFilterMask;
    }
    btScalar addSingleResult(btCollisionWorld::LocalConvexResult &result, bool normalInWorldSpace) override {
        const btCollisionObject *surface = result.m_hitCollisionObject;
        const btVector3 normal = normalInWorldSpace ? result.m_hitNormalLocal
                                                    : surface->getWorldTransform().getBasis() * result.m_hitNormalLocal;
        if (!surface->isStaticOrKinematicObject() || !surface->hasContactResponse()
            || -_motion.dot(normal) < _minDepth) {
            return 1;
        }
        return ClosestConvexResultCallback::addSingleResult(result, normalInWorldSpace);
    }
    btVector3 _motion;
    btScalar _minDepth;
};

/*
 Runs after each physics step. Bullet only looks at where a step leaves a body, so one that moves
 further than half its size can end up behind a thin wall, or the floor of a scanned room, which
 has no thickness. Such a body is put back to where it reached the surface, and the next step
 collides it there. Bullet's own continuous mode is not used: it reports collisions with bodies
 that move along with this one, and keeps contacts of bodies that have been deleted.
 */
static void stopAtSurfaces(btDynamicsWorld *world, btScalar timeStep) {
    for (int i = 0; i < world->getNumCollisionObjects(); i++) {
        btRigidBody *body = btRigidBody::upcast(world->getCollisionObjectArray()[i]);
        if (!body || body->isStaticOrKinematicObject() || !body->isActive() || !body->hasContactResponse()
            || !body->getCollisionShape() || !body->getCollisionShape()->isConvex()) {
            continue;
        }
        btVector3 lo, hi;
        body->getCollisionShape()->getAabb(btTransform::getIdentity(), lo, hi);
        const btVector3 size = hi - lo;
        const btScalar half = size[size.minAxis()] / 2;
        const btVector3 motion = body->getLinearVelocity() * timeStep;
        if (motion.length2() < half * half / 4) {
            continue;
        }

        btTransform to = body->getWorldTransform();
        btTransform from = to;
        from.setOrigin(to.getOrigin() - motion);
        // Smaller than the body, so that it stops a little inside the surface, where Bullet sees it.
        btSphereShape sphere(0.7f * half);
        VROSurfaceSweep sweep(body, from.getOrigin(), to.getOrigin(), half / 2);
        world->convexSweepTest(&sphere, from, to, sweep);
        if (sweep.hasHit()) {
            to.setOrigin(from.getOrigin() + motion * sweep.m_closestHitFraction);
            body->setCenterOfMassTransform(to);
        }
    }
}

VROPhysicsWorld::VROPhysicsWorld() :
    _lastStepTime(0) {
    // Set to a default DbvtBroadphase (Dynamic AABB tree) as recommended by bullet.
    _broadphase = new btDbvtBroadphase();

    // Set up the collision configuration and dispatcher with bullet defaults.
    _collisionConfiguration = new btDefaultCollisionConfiguration();

    _collisionDispatcher = new btCollisionDispatcher(_collisionConfiguration);
    _constraintSolver = new btSequentialImpulseConstraintSolver();

    // Finally, we create the physics world with the prepared configurations.
    _dynamicsWorld = new btDiscreteDynamicsWorld(_collisionDispatcher, _broadphase, _constraintSolver, _collisionConfiguration);

    _dynamicsWorld->setInternalTickCallback(stopAtSurfaces);

    // Default to Earth's gravity if none is set.
    _dynamicsWorld->setGravity({0,-9.81f,0});

    _debugDrawVisible = false;
    _debugDraw = nullptr;
}

VROPhysicsWorld::~VROPhysicsWorld() {
    // Take every object out of the world before letting go of the bodies: clearing
    // _activePhysicsBodies can drop the last reference to a VROPhysicsBody, which deletes its
    // btRigidBody while it is still in the world.
    if (_dynamicsWorld) {
        for (int i = _dynamicsWorld->getNumCollisionObjects() - 1; i >= 0; i--) {
            _dynamicsWorld->removeCollisionObject(_dynamicsWorld->getCollisionObjectArray()[i]);
        }
    }
    _activePhysicsBodies.clear();
    delete _dynamicsWorld;
    delete _constraintSolver;
    delete _collisionDispatcher;
    delete _collisionConfiguration;
    delete _broadphase;

    if (_debugDraw != nullptr) {
        delete _debugDraw;
    }
}

void VROPhysicsWorld::setDebugDrawVisible(bool isVisible) {
    _debugDrawVisible = isVisible;
}

void VROPhysicsWorld::addRigidBody(btRigidBody* body) {
    if (body && _dynamicsWorld) {
        _dynamicsWorld->addRigidBody(body);
    }
}

void VROPhysicsWorld::removeRigidBody(btRigidBody* body) {
    if (body && _dynamicsWorld) {
        _dynamicsWorld->removeRigidBody(body);
    }
}

void VROPhysicsWorld::setGravity(VROVector3f gravity){
    _dynamicsWorld->setGravity({gravity.x, gravity.y, gravity.z});
}

void VROPhysicsWorld::addPhysicsBody(std::shared_ptr<VROPhysicsBody> body) {
    if (_activePhysicsBodies.find(body->getKey()) != _activePhysicsBodies.end()) {
        pwarn("Attempted to add the same physics body twice to the same physics world!");
        return;
    }

    _activePhysicsBodies[body->getKey()] = body;
    btRigidBody* bulletBody = body->getBulletRigidBody();
    if (bulletBody && body->getIsSimulated()){
        _dynamicsWorld->addRigidBody(bulletBody);
    } else {
        perror("Attempted to re-add a VROPhysics body with a mis-configured bulletBody!");
    }
}

void VROPhysicsWorld::removePhysicsBody(std::shared_ptr<VROPhysicsBody> body) {
    if (_activePhysicsBodies.find(body->getKey()) == _activePhysicsBodies.end()) {
        pwarn("Attempted to remove a VROPhysicsBody that does not exist in this physics world!");
        return;
    }

    _activePhysicsBodies.erase(body->getKey());
    // Remove by what Bullet holds, not by getIsSimulated(): setIsSimulated(false) only takes
    // effect at the next computePhysics(), so a body hidden and then detached in the same frame
    // is still in the world with the flag already off. Skipping it here freed a btRigidBody the
    // world still pointed to.
    btRigidBody* bulletBody = body->getBulletRigidBody();
    if (bulletBody && bulletBody->getBroadphaseHandle() != nullptr) {
        _dynamicsWorld->removeRigidBody(bulletBody);
    }
}

void VROPhysicsWorld::computePhysics(const VRORenderContext &context) {
    // Update all VROPhysicsBodies as need be before the physics step.
    std::map<std::string, std::shared_ptr<VROPhysicsBody>>::iterator it;
    for (it = _activePhysicsBodies.begin(); it != _activePhysicsBodies.end(); ++it) {
        std::shared_ptr<VROPhysicsBody> physicsBody = it->second;

        // To update a bullet physics object, it must be removed and added back into the world.
        if (physicsBody->needsBulletUpdate()) {
            btRigidBody *oldBulletBody = physicsBody->getBulletRigidBody();
            _dynamicsWorld->removeRigidBody(oldBulletBody);

            physicsBody->updateBulletRigidBody();

            if (physicsBody->getIsSimulated()) {
                btRigidBody *newBulletBody = physicsBody->getBulletRigidBody();
                _dynamicsWorld->addRigidBody(newBulletBody);
            }
        }

        // Update gravity states for physics bodies
        if (!physicsBody->getUseGravity()) {
            physicsBody->getBulletRigidBody()->setGravity({0,0,0});
        } else {
            physicsBody->getBulletRigidBody()->setGravity(_dynamicsWorld->getGravity());
        }

        physicsBody->updateBulletForces();
        physicsBody->applyPresetVelocity();
    }

    // Step through the physics simulation by the time that really passed, in fixed substeps of
    // kPhysicsStepTime that Bullet interpolates through the motion states. Advancing a fixed
    // kPhysicsStepTime every frame ran the world 1.5x fast at 90 Hz and at half speed at 30 fps.
    // A long gap (the app paused) is capped at kPhysicsMaxSteps substeps.
    double now = VROTimeCurrentSeconds();
    double elapsed = _lastStepTime > 0 ? now - _lastStepTime : kPhysicsStepTime;
    _lastStepTime = now;
    elapsed = std::min(elapsed, (double) (kPhysicsStepTime * kPhysicsMaxSteps));
    _dynamicsWorld->stepSimulation((btScalar) elapsed, (int) kPhysicsMaxSteps, kPhysicsStepTime);

    // Cycle through collisions that has resulted from the step.
    computeCollisions();

    // If debug draw is true, render a set of lines that represents the collision mesh of
    // every physics body contained within this world.
    if (_debugDrawVisible) {
        if (_debugDraw == nullptr) {
            _debugDraw = new VROPhysicsDebugDraw(context.getPencil());
            _debugDraw->setDebugMode(btIDebugDraw::DebugDrawModes::DBG_DrawWireframe);
            _dynamicsWorld->setDebugDrawer(_debugDraw);
        }
        _dynamicsWorld->debugDrawWorld();
    }
}

void VROPhysicsWorld::computeCollisions() {
    /*
     We generate collision pairs in the form of [bodyKeyA][bodyKeyB], where the array row
     [bodyKeyA] represents the body upon which to notify delegates about other bodies (array
     column [bodyKeyB]) that had collided against it. Thus we have a map representing these
     pairs of the form: map<physicsBodyKeyA, map<physicsBodyKeyB, VROCollision>>.
     */
    std::map<std::string, std::map<std::string, VROPhysicsBody::VROCollision>> collidedPairs;

    // Iterate through the dynamic world to generate collidedPairs from bullet's set of
    // collision pairs (manifolds) to be used for notifying our physics delegates.
    int numManifolds = _dynamicsWorld->getDispatcher()->getNumManifolds();
    for (int i = 0; i < numManifolds; i++) {
        btPersistentManifold* contactManifold =  _dynamicsWorld->getDispatcher()->getManifoldByIndexInternal(i);
        int numContacts = contactManifold->getNumContacts();

        // Determine if any contact collidedPoints have been generated by the narrow phase
        // to ensure that a proper contact made collision has occurred.
        if (numContacts <=0) {
            continue;
        }

        // Get the collision objects
        const btCollisionObject *obA = contactManifold->getBody0();
        const btCollisionObject *obB = contactManifold->getBody1();

        // The AR world mesh is a raw btRigidBody with no VROPhysicsBody behind it. It is still a
        // real collider, so a body hitting it must hear about it; it just cannot be the one we
        // notify, and its user pointer is its tag rather than a VROPhysicsBody.
        bool isWorldMeshA = obA->getUserIndex() == kVROPhysicsUserIndexWorldMesh;
        bool isWorldMeshB = obB->getUserIndex() == kVROPhysicsUserIndexWorldMesh;

        // Anything else without a VROPhysicsBody has nothing to notify and nothing to name.
        if ((obA->getUserPointer() == nullptr && !isWorldMeshA) ||
            (obB->getUserPointer() == nullptr && !isWorldMeshB)) {
            continue;
        }

        // Two world mesh bodies cannot collide meaningfully, and neither side could be notified.
        if (isWorldMeshA && isWorldMeshB) {
            continue;
        }

        // Penetration depth given by bullet will be some negative number
        // if they are colliding. Here, we grab the point with shallowest penetration
        // depth to avoid providing geometry-penetrated points.
        float minPenetrationDistance = contactManifold->getContactPoint(0).getDistance();
        btManifoldPoint *bulletPoint = &contactManifold->getContactPoint(0);
        for (int j = 1; j < numContacts; j++) {

            btManifoldPoint *pt = &contactManifold->getContactPoint(j);
            float distance = pt->getDistance();
            if (distance < 0.1f && distance > minPenetrationDistance && pt->getLifeTime() > 10) {
                minPenetrationDistance = distance;
                bulletPoint = pt;
            }
        }

        // If there are no collided contact points for the given manifold, skip.
        if (minPenetrationDistance > 0.1f) {
            continue;
        }

        // Grab collision properties from bullet
        const btVector3& ptA = bulletPoint->getPositionWorldOnA();
        const btVector3& ptB = bulletPoint->getPositionWorldOnB();
        VROVector3f collisionOnBodyA = VROVector3f(ptA.x(), ptA.y(), ptA.z());
        VROVector3f collisionOnBodyB = VROVector3f(ptB.x(), ptB.y(), ptB.z());
        // A world mesh side has no key of its own. It never gets notified, so its key only has to
        // be stable and distinct from any real body's: the delegate reads the tag, not the key.
        static const std::string kWorldMeshKey = "__viro_world_mesh__";

        VROPhysicsBody *vroPhysicsBodyA =
                isWorldMeshA ? nullptr : ((VROPhysicsBody *) obA->getUserPointer());
        VROPhysicsBody *vroPhysicsBodyB =
                isWorldMeshB ? nullptr : ((VROPhysicsBody *) obB->getUserPointer());

        std::string bodyKeyA = isWorldMeshA ? kWorldMeshKey : vroPhysicsBodyA->getKey();
        std::string bodyKeyB = isWorldMeshB ? kWorldMeshKey : vroPhysicsBodyB->getKey();
        auto worldMeshTag = [](const btCollisionObject *ob) -> std::string {
            const std::string *tag = (const std::string *) ob->getUserPointer();
            return tag ? *tag : std::string("world");
        };
        std::string bodyTagA = isWorldMeshA ? worldMeshTag(obA) : vroPhysicsBodyA->getTag();
        std::string bodyTagB = isWorldMeshB ? worldMeshTag(obB) : vroPhysicsBodyB->getTag();

        VROVector3f collidedNormalA = VROVector3f(bulletPoint->m_normalWorldOnB.x(),
                                                  bulletPoint->m_normalWorldOnB.y(),
                                                  bulletPoint->m_normalWorldOnB.z());

        VROVector3f collidedNormalB = VROVector3f(bulletPoint->m_normalWorldOnB.x(),
                                               bulletPoint->m_normalWorldOnB.y(),
                                               bulletPoint->m_normalWorldOnB.z()) * -1;

        /*
         Update the properties of collision pairs in the form of [bodyKeyA][bodyKeyB], where
         the array row [bodyKeyA] represents the body upon which to notify delegates about
         other bodies (the array column [bodyKeyB]) that had collided against it (where
         it had collided, and it's corresponding normals). Thus, to account for notifying
         both collided bodies, we update both pairs as shown below. We also only save
         the shallowest penetration point for a given pair.
         */
        if (collidedPairs[bodyKeyA][bodyKeyB].penetrationDistance > minPenetrationDistance) {
            collidedPairs[bodyKeyA][bodyKeyB].collidedPoint = collisionOnBodyA;
            collidedPairs[bodyKeyA][bodyKeyB].penetrationDistance = minPenetrationDistance;
            collidedPairs[bodyKeyA][bodyKeyB].collidedBodyTag = bodyTagB;
            collidedPairs[bodyKeyA][bodyKeyB].collidedNormal = collidedNormalA;
        }

        if (collidedPairs[bodyKeyB][bodyKeyA].penetrationDistance > minPenetrationDistance) {
            collidedPairs[bodyKeyB][bodyKeyA].collidedPoint = collisionOnBodyB;
            collidedPairs[bodyKeyB][bodyKeyA].penetrationDistance = minPenetrationDistance;
            collidedPairs[bodyKeyB][bodyKeyA].collidedBodyTag = bodyTagA;
            collidedPairs[bodyKeyB][bodyKeyA].collidedNormal = collidedNormalB;
        }
    }

    /*
     Iterate through active vroPhysicsBodies and notify those with attached physics delegates about
     the latest map of collided bodies and it's corresponding VROCollision.
     */
    std::map<std::string, std::shared_ptr<VROPhysicsBody>>::iterator it_body;
    for (it_body = _activePhysicsBodies.begin(); it_body != _activePhysicsBodies.end(); ++it_body) {
        std::shared_ptr<VROPhysicsBody> physicsBodyA = it_body->second;
        std::shared_ptr<VROPhysicsBodyDelegate> delegateA = physicsBodyA->getPhysicsDelegate();
        if (!delegateA){
            continue;
        }

        std::string key = physicsBodyA->getKey();
        delegateA->onEngineCollisionUpdate(key, collidedPairs[key]);
        collidedPairs[key].clear();
    }

    collidedPairs.clear();
}

bool VROPhysicsWorld::findCollisionsWithRay(VROVector3f fromPos, VROVector3f toPos,
                                            bool returnClosest,
                                            std::string rayTag){
    btVector3 from = {fromPos.x, fromPos.y, fromPos.z};
    btVector3 to = {toPos.x, toPos.y, toPos.z};

    // Use Bullet's ClosestRayResultCallback if returnClosest is true
    if (returnClosest) {
        btCollisionWorld::ClosestRayResultCallback result(from, to);
        _dynamicsWorld->rayTest(from, to, result);

        // Return immediately if nothing has hit.
        if (!result.hasHit()) {
            return false;
        }

        // Sanity check ensuring our Bullet / VROPhysics bodies are properly constructed
        if (result.m_collisionObject->getUserPointer() == nullptr ||
            result.m_collisionObject->getUserIndex() == kVROPhysicsUserIndexWorldMesh) {
            perror("Incorrectly constructed bullet rigid body for a VROPhysics body!");
            return false;
        }

        // If available, notify physics delegates about collisions.
        VROPhysicsBody *physicsObj = ((VROPhysicsBody *) result.m_collisionObject->getUserPointer());
        std::shared_ptr<VROPhysicsBodyDelegate> delgate = physicsObj->getPhysicsDelegate();
        if (delgate != nullptr) {
            VROPhysicsBody::VROCollision obj;
            obj.collidedPoint = VROVector3f(result.m_hitPointWorld.x(),
                                            result.m_hitPointWorld.y(),
                                            result.m_hitPointWorld.z());

            obj.collidedNormal = VROVector3f(result.m_hitNormalWorld.x(),
                                             result.m_hitNormalWorld.y(),
                                             result.m_hitNormalWorld.z());
            obj.collidedBodyTag = rayTag;
            delgate->onCollided(physicsObj->getKey(), obj);
        }
    }
    // Else, the user wants all the hit results; use Bullet's AllHitsRayResultCallback
    else {
        btCollisionWorld::AllHitsRayResultCallback results(from, to);
        _dynamicsWorld->rayTest(from, to, results);

        // Return immediately if nothing has hit.
        if (!results.hasHit()) {
            return false;
        }

        // Sanity check to ensure the resulting collision vectors match up (they should).
        passert(results.m_hitPointWorld.size() == results.m_hitNormalWorld.size());
        passert(results.m_collisionObjects.size() == results.m_hitPointWorld.size());

        // Iterate through each collided object and notify delegates.
        for (int i=0;i<results.m_collisionObjects.size();i++) {

            // Sanity check ensuring our Bullet / VROPhysics bodies are properly constructed
            if (results.m_collisionObjects[i]->getUserPointer() == nullptr ||
                results.m_collisionObjects[i]->getUserIndex() == kVROPhysicsUserIndexWorldMesh) {
                perror("Incorrectly constructed bullet rigid body for a VROPhysics body!");
                return false;
            }

            VROPhysicsBody *physicsObj = ((VROPhysicsBody *) results.m_collisionObjects[i]->getUserPointer());
            std::shared_ptr<VROPhysicsBodyDelegate> delgate = physicsObj->getPhysicsDelegate();
            if (delgate != nullptr) {
                VROPhysicsBody::VROCollision obj;
                obj.collidedPoint = VROVector3f(results.m_hitPointWorld[i].x(),
                                                results.m_hitPointWorld[i].y(),
                                                results.m_hitPointWorld[i].z());

                obj.collidedNormal = VROVector3f(results.m_hitNormalWorld[i].x(),
                                                 results.m_hitNormalWorld[i].y(),
                                                 results.m_hitNormalWorld[i].z());
                obj.collidedBodyTag = rayTag;
                delgate->onCollided(physicsObj->getKey(), obj);
            }
        }
    }
    return true;
}

/*
 Performs a collision test by projecting a collision shape into the scene. If checking along a path,
 only the first collided object is notified. Else, all collided objects intersecting the shape
 are notified.
 */
bool VROPhysicsWorld::findCollisionsWithShape(VROVector3f fromPos, VROVector3f toPos,
                                              std::shared_ptr<VROPhysicsShape> shape,
                                              std::string rayTag) {
    if (fromPos == toPos) {
        // We are performing a shapeCollision test at a point
        return collisionTestAtPoint(fromPos, shape, rayTag);
    } else {
        // We are performing a shapeCollision test with start and end points.
        return collisionTestAlongPath(fromPos, toPos, shape, rayTag);
    }
}

bool VROPhysicsWorld::collisionTestAtPoint(VROVector3f pos,
                                           std::shared_ptr<VROPhysicsShape> shape,
                                           std::string rayTag) {
    btVector3 position = {pos.x, pos.y, pos.z};
    btCollisionShape *bulletShape = shape->getBulletShape();
    if (!bulletShape) {
        perr("Attempted to perform a raycast with an invalid VROPhysicsShape!");
        return false;
    }

    // Create a temporary collision object with the provided shape, and add it to the dynamic
    // world to perform the collision test with.
    btCollisionObject* col = new btCollisionObject();
    col->setCollisionShape(bulletShape);
    col->setCollisionFlags(btCollisionObject::CF_STATIC_OBJECT);
    col->setWorldTransform(btTransform(btQuaternion::getIdentity(), position));
    _dynamicsWorld->addCollisionObject(col);

    // Perform the collision contact test
    VROPhysicsContactResultCallback results;
    _dynamicsWorld->contactTest(col, results);

    // Notify the corresponding delegates of collided objects.
    for (VROPhysicsBody::VROCollision collision : results._collisions) {
        if (_activePhysicsBodies.count(collision.collidedBodyTag) == 0){
            continue;
        }
        
        std::shared_ptr<VROPhysicsBody> body = _activePhysicsBodies[collision.collidedBodyTag];
        std::shared_ptr<VROPhysicsBodyDelegate> delegate = body->getPhysicsDelegate();
        if (delegate == nullptr) {
            continue;
        }
        
        collision.collidedBodyTag = rayTag;
        delegate->onCollided(body->getKey(), collision);
    }

    // After the collision tests are done, remove our temporary collision object.
    _dynamicsWorld->removeCollisionObject(col);
    delete(col);

    return results._collisions.size() > 0;
}

bool VROPhysicsWorld::collisionTestAlongPath(VROVector3f fromPos, VROVector3f toPos,
                                             std::shared_ptr<VROPhysicsShape> shape,
                                             std::string rayTag) {
    btVector3 from = {fromPos.x, fromPos.y, fromPos.z};
    btVector3 to = {toPos.x, toPos.y, toPos.z};
    btCollisionShape *bulletShape = shape->getBulletShape();
    if (!bulletShape) {
        perr("Attempted to perform a raycast with an invalid VROPhysicsShape!");
        return false;
    }
    
    // Construct the start and end transform that represents the collision path.
    btTransform fromTrans = btTransform(btQuaternion::getIdentity(), btVector3(fromPos.x, fromPos.y, fromPos.z));
    btTransform toTrans = btTransform(btQuaternion::getIdentity(), btVector3(toPos.x, toPos.y, toPos.z));

    // Perform the ray cast with the convex shape.
    btConvexShape *convexShape = (btConvexShape *)bulletShape;
    btCollisionWorld::ClosestConvexResultCallback result(from, to);
    _dynamicsWorld->convexSweepTest(convexShape, fromTrans, toTrans, result);

    // Return immediately if nothing has hit.
    if (!result.hasHit()) {
        return false;
    }

    // Sanity check ensuring our Bullet / VROPhysics bodies are properly constructed
    if (result.m_hitCollisionObject->getUserPointer() == nullptr ||
        result.m_hitCollisionObject->getUserIndex() == kVROPhysicsUserIndexWorldMesh) {
        perror("Incorrectly constructed bullet rigid body for a VROPhysics body!");
        return false;
    }

    // Notify physics delegates about raycast collision results if available.
    VROPhysicsBody *physicsObj = ((VROPhysicsBody *) result.m_hitCollisionObject->getUserPointer());
    std::shared_ptr<VROPhysicsBodyDelegate> delgate = physicsObj->getPhysicsDelegate();
    if (delgate != nullptr) {
        VROPhysicsBody::VROCollision obj;
        obj.collidedPoint = VROVector3f(result.m_hitPointWorld.x(),
                                        result.m_hitPointWorld.y(),
                                        result.m_hitPointWorld.z());
            
        obj.collidedNormal = VROVector3f(result.m_hitNormalWorld.x(),
                                         result.m_hitNormalWorld.y(),
                                         result.m_hitNormalWorld.z());
        obj.collidedBodyTag = rayTag;
        delgate->onCollided(physicsObj->getKey(), obj);
    }
    return true;
}
