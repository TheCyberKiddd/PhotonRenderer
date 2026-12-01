#include "photon_camera.h"

#include <cmath>

namespace cyber::photon
{

namespace
{

constexpr float kLookSensitivity = 0.0032f;  // radians per pixel
constexpr float kMaxPitch = 1.553f;          // just short of straight up or down

}  // namespace

void CameraController::Reset(Vec3 position, float yawRadians, float pitchRadians) noexcept
{
    m_position = position;
    m_yaw = yawRadians;
    m_pitch = pitchRadians;
    m_velocity = Vec3{};
    m_orbiting = false;
    m_focusing = false;
}

Vec3 CameraController::Forward() const noexcept
{
    return {-std::sin(m_yaw) * std::cos(m_pitch), std::sin(m_pitch),
            -std::cos(m_yaw) * std::cos(m_pitch)};
}

Vec3 CameraController::Right() const noexcept
{
    return {std::cos(m_yaw), 0.0f, -std::sin(m_yaw)};
}

Vec3 CameraController::Up() const noexcept
{
    return Cross(Right(), Forward());
}

bool CameraController::WantsMouseLock(const CameraInput& input) const noexcept
{
    return input.leftButton || input.rightButton || input.middleButton;
}

void CameraController::Focus(Vec3 target, float distance) noexcept
{
    m_focusing = true;
    m_focusTarget = target - Forward() * distance;
    m_orbitPivot = target;
    m_orbitDistance = distance;
}

bool CameraController::Update(const CameraInput& input, float dt) noexcept
{
    const Vec3 startPosition = m_position;
    const float startYaw = m_yaw;
    const float startPitch = m_pitch;
    const float dx = input.mouseDx;
    const float dy = input.mouseDy;
    const bool lmb = input.leftButton;
    const bool rmb = input.rightButton;
    const bool mmb = input.middleButton;
    // Unreal scales drag movement with the fly speed so it stays useful at
    // every scale.
    const float dragScale = 0.0035f * m_speed;

    if (input.alt && (lmb || rmb || mmb))
    {
        if (!m_orbiting)
        {
            m_orbiting = true;
            m_orbitPivot =
                input.pivotValid ? input.pivot : m_position + Forward() * m_orbitDistance;
            m_orbitDistance = Length(m_orbitPivot - m_position);
            if (m_orbitDistance < 0.25f)
                m_orbitDistance = 0.25f;
        }
        if (lmb)
        {
            m_yaw -= dx * kLookSensitivity;
            m_pitch = Clamp(m_pitch - dy * kLookSensitivity, -kMaxPitch, kMaxPitch);
        }
        else if (rmb)
        {
            m_orbitDistance *= std::exp((dx + dy) * 0.004f);
            m_orbitDistance = Clamp(m_orbitDistance, 0.25f, 500.0f);
        }
        else
        {
            const float pan = 0.0015f * m_orbitDistance;
            m_orbitPivot += Right() * (-dx * pan) + Up() * (dy * pan);
        }
        m_position = m_orbitPivot - Forward() * m_orbitDistance;
        m_focusing = false;
        m_velocity = Vec3{};
    }
    else
    {
        m_orbiting = false;
        if (rmb && !lmb)
        {
            // Fly mode.
            m_yaw -= dx * kLookSensitivity;
            m_pitch = Clamp(m_pitch - dy * kLookSensitivity, -kMaxPitch, kMaxPitch);
            if (input.wheel != 0.0f)
                m_speed = Clamp(m_speed * std::pow(1.25f, input.wheel), 0.25f, 200.0f);
        }
        else if (lmb && rmb)
        {
            m_position += Right() * (dx * dragScale) + V3(0.0f, -dy * dragScale, 0.0f);
        }
        else if (mmb)
        {
            m_position += Right() * (dx * dragScale) + Up() * (-dy * dragScale);
        }
        else if (lmb)
        {
            m_yaw -= dx * kLookSensitivity;
            const Vec3 flat = Normalize(V3(Forward().x, 0.0f, Forward().z));
            m_position += flat * (-dy * dragScale * 2.0f);
        }
        if (!rmb && input.wheel != 0.0f)
            m_position += Forward() * (input.wheel * 0.12f * m_speed);

        // The caller gates the keys: WASD/QE only while flying (as in Unreal),
        // arrows always.
        Vec3 wish{};
        if (input.forward)
            wish += Forward();
        if (input.back)
            wish -= Forward();
        if (input.right)
            wish += Right();
        if (input.left)
            wish -= Right();
        if (input.up)
            wish += V3(0.0f, 1.0f, 0.0f);
        if (input.down)
            wish -= V3(0.0f, 1.0f, 0.0f);
        const float boost = input.shift ? 3.0f : 1.0f;
        const Vec3 target = Length(wish) > 0.0f ? Normalize(wish) * (m_speed * boost) : Vec3{};
        // A short ease in and out takes the jolt out of key presses.
        const float k = 1.0f - std::exp(-dt * 14.0f);
        m_velocity = Lerp(m_velocity, target, k);
        if (Length(m_velocity) < 1.0e-3f && Length(target) == 0.0f)
            m_velocity = Vec3{};
        m_position += m_velocity * dt;
        if (Length(wish) > 0.0f || lmb || rmb || mmb || input.wheel != 0.0f)
            m_focusing = false;
    }

    if (m_focusing)
    {
        const float k = 1.0f - std::exp(-dt * 8.0f);
        m_position = Lerp(m_position, m_focusTarget, k);
        if (Length(m_position - m_focusTarget) < 0.002f)
        {
            m_position = m_focusTarget;
            m_focusing = false;
        }
    }

    return Length(m_position - startPosition) > 1.0e-6f || m_yaw != startYaw ||
           m_pitch != startPitch;
}

}  // namespace cyber::photon
