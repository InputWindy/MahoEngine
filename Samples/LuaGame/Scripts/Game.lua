-- LUMEN HOP · A night courier's route across three ponds.
-- Copyright (c) 2026 Maho Engine contributors.
-- Each # holds a light. The flag opens when the last one is taken.
local ponds = {
    {"S####", "#####", "####G"},
    {"S#####", "##..##", "######", "G#####"},
    {"S###.##", "####.##", "##.####", "##.####", "####..G"},
}
local ready, playing, stranded, cleared, won = 0, 1, 2, 3, 4
local directions = { left = {-1, 0}, right = {1, 0}, up = {0, -1}, down = {0, 1} }
local jumpTime = 0.14

Maho.Component { Name = "Route", Version = 1, Fields = {
    pond = "int", phase = "int", lights = "int", total = "int", clock = "number",
    serial = "int", dx = "int", dy = "int", pending = "int",
} }
Maho.Component { Name = "Frog", Version = 1, Fields = {
    x = "int", y = "int", fromX = "int", fromY = "int", flight = "number",
} }
Maho.Component { Name = "Pad", Version = 1, Fields = {
    x = "int", y = "int", goal = "bool", lit = "bool", sunk = "bool",
} }

local function plant(ctx, route, frog, index, phase)
    route.pond, route.phase, route.lights, route.dx, route.dy = index, phase, 0, 0, 0
    for y, row in ipairs(ponds[index]) do
        for x = 1, #row do
            local tile = row:sub(x, x)
            if tile ~= "." then
                ctx:Spawn { Pad = {x=x, y=y, goal=tile=="G", lit=tile=="#", sunk=false} }
                if tile == "#" then route.lights = route.lights + 1 end
                if tile == "S" then
                    frog.x, frog.y, frog.fromX, frog.fromY, frog.flight = x, y, x, y, 0
                end
            end
        end
    end
    route.total = route.lights
end

Maho.GameplayFeature {
    Name = "Pond", Order = 10, Structural = true, Write = {"Route", "Frog", "Pad"},
    OnAttach = function(ctx)
        local route, frog = {clock=0, serial=0}, {}
        plant(ctx, route, frog, 1, ready)
        ctx:Spawn { Route = route, Frog = frog }
    end,
    OnBeginFrame = function(ctx)
        local input = ctx.Input
        for _, route in ctx:Query("Route") do
            -- Keep a start/reset across render-only frames. Direction changes
            -- coalesce during a jump and never replace pending level transitions.
            if input.serial == route.serial then return end
            route.serial = input.serial
            local action = input.action
            if action == "reset" then route.pending = 2
            elseif action == "start" and route.phase ~= playing then route.pending = 1
            elseif route.phase == playing and directions[action] then
                route.dx, route.dy = table.unpack(directions[action])
            end
        end
    end,
    OnFixedTick = function(ctx)
        for _, route, frog in ctx:Query("Route", "Frog") do
            if route.pending == 0 then return end
            local index = route.pond
            if route.pending == 1 and route.phase == cleared then index = index + 1 end
            if route.pending == 1 and route.phase == won then index = 1 end
            route.pending = 0
            for id in ctx:Query("Pad") do ctx:Destroy(id) end
            plant(ctx, route, frog, index, playing)
        end
    end,
}

local function available(pad, route)
    return not pad.sunk and (not pad.goal or route.lights == 0)
end

Maho.GameplayFeature {
    Name = "Hop", Order = 20, After = {"Pond"}, Write = {"Route", "Frog", "Pad"},
    OnFixedTick = function(ctx)
        for _, route, frog in ctx:Query("Route", "Frog") do
            route.clock = route.clock + ctx.DeltaTime
            if route.phase ~= playing then return end
            if frog.flight > 0 then
                frog.flight = math.max(0, frog.flight - ctx.DeltaTime)
                if frog.flight > 0 then return end
                local exits = 0
                for _, pad in ctx:Query("Pad") do
                    local dist = math.abs(frog.x - pad.x) + math.abs(frog.y - pad.y)
                    if dist == 0 and pad.goal then
                        route.phase = route.pond == #ponds and won or cleared
                        return
                    end
                    if dist == 1 and available(pad, route) then exits = exits + 1 end
                end
                if exits == 0 then route.phase = stranded return end
            end
            if route.dx == 0 and route.dy == 0 then return end
            local x, y = frog.x + route.dx, frog.y + route.dy
            route.dx, route.dy = 0, 0
            local origin, target
            for _, pad in ctx:Query("Pad") do
                if pad.x == frog.x and pad.y == frog.y then origin = pad end
                if pad.x == x and pad.y == y then target = pad end
            end
            if not target or not available(target, route) then return end
            origin.sunk = true
            if target.lit then
                target.lit = false
                route.lights = route.lights - 1
            end
            frog.fromX, frog.fromY = frog.x, frog.y
            frog.x, frog.y, frog.flight = x, y, jumpTime
        end
    end,
}

-- The host understands only atlas rectangles and pixel lettering. Composition,
-- animation, HUD and prompts are produced here, after the fixed steps finish.
local function draw(ctx, route, frog)
    local sprites = {}
    local function put(...) sprites[#sprites + 1] = {...} end
    local function text(x, y, value, size, ink)
        put("text", x, y, value, size, ink)
    end
    local function center(y, value, ink)
        text(160 - math.floor(#value * 2.5), y, value, 1, ink)
    end
    local t = route.clock
    put("sky", 0, 0, 320, 47)
    put("mist", 0, 26, 320, 18)
    put("haze", 0, 35, 320, 9)
    put("moon", 147, 9, 26, 26)
    for i = 1, 12 do
        put("star", 105 + i * 37 % 110, 5 + i * 11 % 25, 2 + i % 2, 2 + i % 2)
    end
    for i = 0, 12 do
        put("ridge", i * 24, 29 + i * 7 % 10, 32, 16)
    end
    put("pond", 0, 43, 320, 123)
    put("deep", 0, 125, 320, 43)
    for i = 1, 55 do
        local x = (i * 67) % 302 + math.floor(3 * math.sin(t * 1.5 + i)) + 5
        put("wave", x, 45 + i * 29 % 116, 8 + i % 13, 2)
    end
    for i = 1, 8 do
        put("reed", 1 + i % 3 * 8, 40 + i * 14, 18, 26)
        put("reed", 290 + i % 3 * 6, 35 + i * 15, 18, 26)
    end
    for i = 1, 11 do
        local x = 12 + (i * 51) % 37 + (i % 2) * 254
        local y = 58 + i * 21 % 87 + math.floor(3 * math.sin(t * 2 + i))
        put("star", x, y, 3, 3)
    end

    local rows = ponds[route.pond]
    local function location(x, y)
        return 160 + (x - (#rows[1]+1)/2) * (route.pond == 1 and 39 or 34),
               103 + (y - (#rows+1)/2) * (route.pond == 1 and 32 or 23)
    end
    for _, pad in ctx:Query("Pad") do
        local x, y = location(pad.x, pad.y)
        if pad.sunk then
            put("ripple", x - 11, y, 22, 5)
        else
            put("pad", x - 14, y - 7, 28, 17)
            if pad.lit then
                local lift = math.floor(1.5 * math.sin(t * 3 + x))
                put("glow", x - 8, y - 14 + lift, 16, 16)
                put("star", x - 4, y - 10 + lift, 8, 9)
            elseif pad.goal then
                put(route.lights == 0 and "flag" or "locked", x - 5, y - 17, 14, 18)
            end
        end
    end
    local x, y = location(frog.x, frog.y)
    local ox, oy = location(frog.fromX, frog.fromY)
    local f = frog.flight / jumpTime
    x = math.floor(x + (ox - x) * f)
    y = math.floor(y + (oy - y) * f - 39 * f * (1-f))
    local lift = f > 0 and 1 or math.floor(math.sin(t * 4) + 0.5)
    put("frog", x - 10, y - 14 - lift, 20, 17 + lift)

    text(11, 12, "LUMEN HOP", 2, "shade")
    text(11, 10, "LUMEN HOP", 2, "white")
    text(235, 8, "POND " .. route.pond .. "/" .. #ponds, 1, "mint")
    put("star", 235, 19, 8, 9)
    text(248, 18, string.format("%02d/%02d", route.total - route.lights, route.total), 2, "gold")

    put("sky", 0, 165, 320, 35)
    put("rim", 0, 165, 320, 1)
    local phase = route.phase
    if phase == playing then
        center(173, route.lights == 0 and "THE FLAG IS LIT  /  HOP TO IT"
               or "COLLECT ALL LIGHTS  /  EACH PAD SINKS", "gold")
        center(187, "ARROWS OR WASD  HOP     R  RETRY     ESC  EXIT", "mint")
    else
        local heading, prompt = "TAKE ALL LIGHTS THEN REACH THE FLAG", "SPACE  START"
        if phase == stranded then heading, prompt = "NO MORE HOPS", "SPACE  RETRY" end
        if phase == cleared then heading, prompt = "POND CLEAR", "SPACE  NEXT POND" end
        if phase == won then heading, prompt = "ALL PONDS ALIGHT", "SPACE  PLAY AGAIN" end
        center(172, heading, phase == stranded and "rose" or "white")
        put("button", 107, 183, 105, 12)
        center(186, prompt, "shade")
    end
    ctx:Output {sprites=sprites, pond=route.pond, phase=phase, left=route.lights, x=frog.x, y=frog.y}
end

Maho.GameplayFeature {
    Name = "Lanterns", Order = 30, After = {"Hop"}, Read = {"Route", "Frog", "Pad"},
    OnTick = function(ctx)
        for _, route, frog in ctx:Query("Route", "Frog") do draw(ctx, route, frog) end
    end,
}
