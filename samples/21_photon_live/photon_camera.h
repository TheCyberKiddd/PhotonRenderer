#pragma once

// Unreal Engine viewport camera controls.
//
//   RMB + mouse           look around
//   RMB + W A S D         fly; Q / E down / up; Shift faster
//   RMB + mouse wheel     change fly speed
//   LMB drag              move forward / back and turn
//   MMB drag, LMB + RMB   pan (truck and pedestal)
//   Mouse wheel           dolly forward / back
//   Alt + LMB             orbit the point under the view centre
//   Alt + RMB             dolly towards / away from the orbit point
//   Alt + MMB             pan the orbit point with the camera
//   F                     focus the point under the view centre
//   Arrow keys            move forward / back and strafe

#include <cyber/photon/math.h>

namespace cyber::photon
{

struct CameraInput
{
    bool leftButton = false;
    bool rightButton = false;
    bool middleButton = false;
    bool alt = false;
    bool shift = false;
    bool forward = false;
    bool back = false;
    bool left = false;
    bool right = false;
    bool up = false;
    bool down = false;
    float mouseDx = 0.0f;  // pixels this frame
    float mouseDy = 0.0f;
    float wheel = 0.0f;  // notches this frame
    // Set when the caller has the point under the view centre (for orbit and
    // focus); `pivotDistance` is its distance along the view direction.
    bool pivotValid = false;
    Vec3 pivot{};
};

class CameraController
{
public:
    void Reset(Vec3 position, float yawRadians, float pitchRadians) noexcept;

    // Applies one frame of input. Returns true when the camera moved.
    bool Update(const CameraInput& input, float dt) noexcept;

    // Starts a smooth move that frames `target` from `distance` away.
    void Focus(Vec3 target, float distance) noexcept;

    [[nodiscard]] Vec3 Position() const noexcept
    {
        return m_position;
    }
    [[nodiscard]] Vec3 Forward() const noexcept;
    [[nodiscard]] Vec3 Right() const noexcept;
    [[nodiscard]] Vec3 Up() const noexcept;
    [[nodiscard]] float Speed() const noexcept
    {
        return m_speed;
    }
    // True while a mouse drag or fly key is moving the camera; the caller uses
    // it to hide and lock the cursor the way Unreal does.
    [[nodiscard]] bool WantsMouseLock(const CameraInput& input) const noexcept;

private:
    Vec3 m_position{0.0f, 1.7f, 9.0f};
    float m_yaw = 0.0f;
    float m_pitch = 0.0f;
    float m_speed = 4.0f;
    Vec3 m_velocity{};
    Vec3 m_orbitPivot{};
    float m_orbitDistance = 8.0f;
    bool m_orbiting = false;
    bool m_focusing = false;
    Vec3 m_focusTarget{};
};

}  // namespace cyber::photon
