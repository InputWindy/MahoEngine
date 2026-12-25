-- ClassicRTS Layer 5 Static Data: Warheads with Armor-Type Verses[] Multipliers & Splash Falloff
-- ArmorType: None, Flak, Plate, Light, Medium, Heavy, Wood, Steel, Concrete
return {
    warheads = {
        {
            key = "small_arms",
            splash_radius = 0.0,
            splash_min_factor = 1.0,
            friendly_fire = false,
            verses = {
                None = 1.00, Flak = 0.85, Plate = 0.70,
                Light = 0.45, Medium = 0.25, Heavy = 0.15,
                Wood = 0.40, Steel = 0.20, Concrete = 0.15,
            },
        },
        {
            key = "ap_shell",
            splash_radius = 0.45,
            splash_min_factor = 0.50,
            friendly_fire = false,
            verses = {
                None = 0.35, Flak = 0.35, Plate = 0.45,
                Light = 0.85, Medium = 1.00, Heavy = 1.15,
                Wood = 0.75, Steel = 0.90, Concrete = 0.65,
            },
        },
        {
            key = "he_rocket",
            splash_radius = 1.65,
            splash_min_factor = 0.30,
            friendly_fire = false,
            verses = {
                None = 0.95, Flak = 0.85, Plate = 0.80,
                Light = 0.90, Medium = 0.85, Heavy = 0.75,
                Wood = 1.10, Steel = 0.95, Concrete = 0.80,
            },
        },
        {
            key = "prism_beam",
            splash_radius = 0.80,
            splash_min_factor = 0.60,
            friendly_fire = false,
            verses = {
                None = 1.10, Flak = 1.00, Plate = 0.90,
                Light = 1.00, Medium = 0.95, Heavy = 0.90,
                Wood = 1.25, Steel = 1.10, Concrete = 1.00,
            },
        },
    },
}
