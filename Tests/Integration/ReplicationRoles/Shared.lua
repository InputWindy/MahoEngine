-- Copyright (c) 2026 Maho Engine contributors.
local M = require("maho")
local Actor = M.Component{Name="Actor", Version=1, Fields={HP=M.Int32()}}
M.Replication{Component=Actor, Domains={
    {Name="Vital", Id=1, Fields={"HP"}, Audience=M.Audience.Relevant, Authority=M.Authority.Server}
}}
local Attack = M.NetworkCommand{Name="Attack", Id=3, Version=1,
    Direction=M.Direction.OwnerToAuthority, Fields={Amount=M.Int32()}}
return {Actor=Actor, Attack=Attack}
