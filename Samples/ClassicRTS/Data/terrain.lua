-- ClassicRTS Layer 5 Static Data: Terrain LandType x SpeedType Passability & Cost Matrix
-- SpeedType ids: 0 = Foot, 1 = Wheel, 2 = Track, 3 = Hover, 4 = Air
return {
    terrains = {
        {
            key = "grass",
            id = 0,
            buildable = true,
            has_ore = false,
            -- Speed multipliers per SpeedType (0.0 = impassable)
            speed = { Foot = 1.0, Wheel = 0.9, Track = 1.0, Hover = 1.0, Air = 1.0 },
        },
        {
            key = "ore",
            id = 1,
            buildable = false,
            has_ore = true,
            default_ore = 600,
            speed = { Foot = 0.95, Wheel = 0.85, Track = 0.95, Hover = 1.0, Air = 1.0 },
        },
        {
            key = "water",
            id = 2,
            buildable = false,
            has_ore = false,
            speed = { Foot = 0.0, Wheel = 0.0, Track = 0.0, Hover = 1.0, Air = 1.0 },
        },
        {
            key = "road",
            id = 3,
            buildable = true,
            has_ore = false,
            speed = { Foot = 1.05, Wheel = 1.15, Track = 1.08, Hover = 1.0, Air = 1.0 },
        },
    },
}
