-- ClassicRTS Layer 5 Static Data: Factions & Starting Diplomacy/Economy
return {
    factions = {
        {
            id = 0,
            key = "allied",
            display_name = "Allied Forces",
            color = { 0.22, 0.54, 0.95, 1.0 },
            starting_credits = 2500,
            base_population_cap = 60,
            is_ai_default = false,
            allies = { 0 },
        },
        {
            id = 1,
            key = "soviet",
            display_name = "Red Directorate",
            color = { 0.88, 0.22, 0.22, 1.0 },
            starting_credits = 2500,
            base_population_cap = 60,
            is_ai_default = true,
            allies = { 1 },
        },
    },
}
