-- Copyright (c) 2026 Maho Engine contributors.
local M, G = require("maho"), require("Game.Shared")
local ok, why = pcall(require, "Game.".."Server")
assert(not ok and why:find("outside the gameplay manifest",1,true))
M.GameplayFeature{
    Name="MahoTestClientLuaMarker", Execution=M.Execution.Client,
    Access={Read={G.Actor}, Commands={"Shared.Bonus","Client.Value",G.Attack}},
    Observe={{Component=G.Actor,Fields={"HP"},Source=M.ChangeSource.Replication}},
    OnAttach=function(ctx)
        ctx:Output(ctx:Inspect("Shared.Bonus") + ctx:Inspect("Client.Value"))
    end,
    OnTick=function(ctx)
        for e in ctx:Query(G.Actor) do
            if ctx:IsOwner(e) then
                ctx:Submit(G.Attack,e,{Amount=ctx:Inspect("Shared.Bonus") + ctx:Inspect("Client.Value")})
            end
        end
    end,
    OnChanged=function(ctx,e,change) ctx:Output(change.New.HP) end
}
