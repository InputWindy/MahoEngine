-- ClassicRTS Layer 5 Static Data: Projectile Templates (Hitscan / Ballistic / Missile / Beam)
return {
    projectiles = {
        {
            key = "bullet_fast",
            kind = "Hitscan",
            speed = 48.0,
            arc_height = 0.0,
            homing = false,
            turn_rate = 0.0,
            inaccuracy = 0.0,
        },
        {
            key = "tank_shell",
            kind = "Ballistic",
            speed = 18.0,
            arc_height = 0.35,
            homing = false,
            turn_rate = 0.0,
            inaccuracy = 0.0,
        },
        {
            key = "homing_missile",
            kind = "Missile",
            speed = 12.0,
            arc_height = 0.55,
            homing = true,
            turn_rate = 6.0,
            inaccuracy = 0.0,
        },
        {
            key = "laser_beam",
            kind = "Beam",
            speed = 999.0,
            arc_height = 0.0,
            homing = false,
            turn_rate = 0.0,
            inaccuracy = 0.0,
        },
    },
}
