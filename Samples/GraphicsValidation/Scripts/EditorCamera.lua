-- Copyright (c) 2026 Maho Engine contributors.
-- Island preview fly camera. The scene is Y-up, looking down local -Z.
-- Each VM owns one camera. Positions come from the ECS world transform.
EditorCamera = {}

local pi, sin, cos, sqrt = math.pi, math.sin, math.cos, math.sqrt
local sensitivity, pitchLimit = math.rad(0.14), math.rad(89)
local home, yaw, pitch, speed

local function reset()
    yaw, pitch, speed = home[4], home[5], 6.0
    return home
end

function EditorCamera.adopt(x, y, z, fx, fy, fz)
    -- Extract heading and elevation directly from the authored view's W row.
    home = {x, y, z, math.atan(fx, -fz), math.atan(fy, sqrt(fx*fx + fz*fz))}
    return reset()
end

function EditorCamera.tick(dt, x, y, z, forward, right, up, mouseX, mouseY, wheel, fast, slow, restore)
    if restore then return reset() end

    -- Mouse travel is already integrated, unlike held keys.
    yaw = (yaw + mouseX * sensitivity + pi) % (2*pi) - pi
    pitch = math.max(-pitchLimit, math.min(pitchLimit, pitch - mouseY * sensitivity))
    speed = math.max(0.05, math.min(256.0, speed * (1.25 ^ wheel)))

    local sy, cy, cp = sin(yaw), cos(yaw), cos(pitch)
    local dx = forward * cp * sy + right * cy
    local dy = forward * sin(pitch) + up
    local dz = -forward * cp * cy + right * sy
    local scale = (fast and 5.0 or 1.0) * (slow and 0.15 or 1.0)
    -- Cap a stalled frame and prevent faster diagonal movement.
    local distance = speed * scale * math.min(dt, 0.1) / math.max(1.0, sqrt(dx*dx + dy*dy + dz*dz))
    return {x + dx*distance, y + dy*distance, z + dz*distance, yaw, pitch}
end
