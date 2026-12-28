-- Copyright (c) 2026 Maho Engine contributors.
local M, G = require("maho"), require("Game.Shared")
local ok, why = pcall(require, "Game.".."Client")
assert(not ok and why:find("outside the gameplay manifest",1,true))
M.GameplayFeature{
    Name="MahoTestServerLuaMarker", Execution=M.Execution.Authority,
    Access={Write={"Replication",G.Actor},Commands={"Shared.Bonus","Server.Value"},Structural=true},
    Handles={G.Attack},
    OnAttach=function(ctx)
        local hp = ctx:Inspect("Shared.Bonus") + ctx:Inspect("Server.Value")
        ctx:Spawn{Replication={Controller=21},[G.Actor]={HP=hp}}
        ctx:Output(hp)
    end,
    OnCommand=function(ctx,cmd)
        local actor = ctx:Get(cmd.Entity,G.Actor)
        actor.HP = actor.HP - cmd.Data.Amount
        return M.Decision.Accept
    end
}
