-- Policy only. Commands cross the same native validation boundary as player orders.
Maho.Component {Name="CommanderMemory",Version=2,Fields={
    teamAt="int", wave="int", train="int"
}}
Maho.GameplayFeature {
    Name="Commander", Order=10, Before={"Battle"},
    Access={Write={"CommanderMemory"},Structural=true,Commands={"Issue"}},
    OnAttach=function(ctx)
        ctx:Spawn{CommanderMemory={teamAt=0,wave=0,train=0}}
    end,
    OnFixedTick=function(ctx)
        local v=ctx.Input
        for _,mem in ctx:Query("CommanderMemory") do
            local function order(role) ctx:Command("Issue",0,{role=role}) end
            -- Input is the previous completed frame. The first computer seat
            -- has a one-time team offset and a separate 30-frame house poll.
            local now=v.frame+1
            if now==1 then
                order("computer")
                mem.teamAt=v.teamDelay+175
            end
            if v.mcv~=0 then
                if now>=v.deployAt then order("deploy") end
                return
            end
            if now>=mem.teamAt then mem.teamAt=now+v.teamDelay
            elseif (now+3)%30~=0 then return end
            order("economy")
            order("guardArmor")
            order("buildBase")
            if v.factory~=0 and v.vehicles==0 and v.refinery~=0 and v.miners==0 then
                order("miner")
            elseif v.frame>=mem.train then
                if v.barracks~=0 and v.infantry==0 and v.cash>450 then order("soldier") end
                if v.factory~=0 and v.vehicles==0 and v.cash>800 then order("tank") end
                mem.train=v.frame+({240,96,48})[v.level]
            end
            if v.forces>=7-v.level and v.frame>mem.wave and v.frame>({4320,2655,1350})[v.level] then
                order("assault")
                mem.wave=v.frame+1800-360*v.level
            end
            if v.armed~=0 then order("strike") end
        end
    end
}
