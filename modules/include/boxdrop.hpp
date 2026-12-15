#pragma once
#include "module.hpp"

namespace VRCA {

    // BOX DROP -- the reverse of GoGoLoco.
    //
    // GoGoLoco pins your networked CAPSULE (the box others click, the thing an ESP anchors to) on
    // the ground and floats your AVATAR up with IK: box stays, avatar rises. This does the
    // opposite. Your local player is never touched -- you play exactly where you are -- but the
    // POSITION written into your OUTBOUND pose is offset, so everyone else's copy of your box
    // drops through the map and your nameplate is nowhere near your avatar.
    //
    // THE SEAM. Where your position is written into the outbound pose, BEFORE quantisation:
    //   * LEGACY (the build the C# mod ran on, tried first): the network serializer's method taking
    //     (Player, Vector3, Vector3, String, Int32), by name and signature.
    //   * THIS BUILD: the serializer is renamed and no longer takes a Vector3 at all. Your capsule
    //     leaves through the PHYSICS-SYNC component on VRCPlayer[Local] (VRC.Core.Networking.
    //     ISyncPhysics): its Encode(FlatBufferBuilder8) hands its sample to a static writer
    //     (FlatBufferBuilder, Vector3T, QuaternionT, Byte) that copies the Vector3T into event 12.
    //     Both are found by SHAPE (surviving member and parameter type names); the Vector3T is
    //     offset only while YOUR component's encode is on the stack, then put back.
    //
    // WHY A HOOK AND NOT A TRANSFORM WRITE. The rotator writes the rig's ROTATION locally and lets
    // VRChat serialise it, which works only because the desktop camera is rebuilt from mouse-look.
    // POSITION has no such free ride: moving the rig moves YOU. Intercepting the serialise is the
    // only way to move the sent box without moving yourself.
    //
    // STAGED AND FAIL-OPEN. The seam is found by SIGNATURE, never by a per-build name; the first
    // sends are LOGGED (against your rig's world position on this build) so the real position
    // field is read rather than guessed, and the offset arms only once it is confirmed; and it is
    // applied under a guard. If anything is off, the log says so and the original runs untouched:
    // sync is never broken, at worst the box does not move.
    class BoxDropModule : public Module {
    public:
        BoxDropModule();
        void OnUpdate()  override;
        void OnEnable()  override;
        void OnDisable() override;

        static void SetAxis(char axis, float v);

    private:
        int    m_attempts = 0;
        double m_next = 0.0;
    };
}
