-- Copyright (c) 2026 Maho Engine contributors.
-- Tables below are detached values. No registry column or VM handle crosses a phase.
local host = __GameplayHost
__GameplayHost = nil
local M, components, features, handlers = {}, {}, {}, {}
local replications, commands = {}, {}
Maho = M
package.loaded.maho = M
local sealed = false
local phases = {"OnAttach","OnBeginFrame","OnFixedTick","OnTick","OnOriginShift","OnDetach",
    "OnCommand","OnChanged","OnDecision","OnEvent"}
M.Audience={Relevant="Relevant",Owner="Owner",NonOwnerRelevant="NonOwnerRelevant"}
M.Authority={Server="Server"}
M.Direction={OwnerToAuthority="OwnerToAuthority",AuthorityToOwner="AuthorityToOwner",
    AuthorityToRelevant="AuthorityToRelevant",AuthorityToObserver="AuthorityToObserver"}
M.Reference={Entity="Entity",Parent="Parent"}
M.Execution={Authority="Authority",Client="Client"}
M.ChangeSource={Replication="Replication"}
M.Decision={Accept="Accept",Reject="Reject",Defer="Defer"}
-- In particular, an unknown execution side must not silently become "run on both".
for _,values in ipairs{M.Audience,M.Authority,M.Direction,M.Reference,M.Execution,M.ChangeSource,M.Decision} do
    setmetatable(values,{__index=function(_,key) error("unknown replication option "..tostring(key)) end})
end
local function descriptor(kind, default)
    return function(value)
        if value == nil then value = default end
        return {Kind=kind, Default=value}
    end
end
M.Bool, M.Int, M.Number = descriptor("bool",false), descriptor("int",0), descriptor("number",0.0)
M.Double, M.Int64 = M.Number, M.Int
M.UInt32, M.Int32, M.Float = descriptor("uint32",0), descriptor("int32",0), descriptor("float",0)
M.UInt64 = descriptor("uint64",string.rep("0",16))
M.Entity = descriptor("entity",0)
M.AssetGuid, M.EntityGuid = descriptor("assetguid",string.rep("0",32)), descriptor("entityguid",string.rep("0",32))
for n=2,4 do
    M["Float"..n] = function(...)
        local values = {...}
        if #values == 0 then for i=1,n do values[i]=0 end end
        return {Kind="float"..n, Default=values}
    end
end
function M.Quaternion(x,y,z,w) return M.Float4(x or 0,y or 0,z or 0,w or 1) end
function M.Struct(fields) return {Children=fields} end
function M.FixedArray(item,n)
    assert(math.type(n)=="integer" and n>0 and n<=1024, "invalid fixed capacity")
    local fields={}
    for i=1,n do fields[i]=item end
    return M.Struct(fields)
end
function M.Enum(values, initial)
    assert(type(values)=="table" and #values>0)
    return {Kind="int32",Default=initial or values[1],Values=values}
end

local function flatten(out,fields,prefix,depth)
    assert(depth<12 and type(fields)=="table","invalid fixed layout")
    for k,v in pairs(fields) do
        assert((type(k)=="string" and k:match("^[%a_][%w_]*$")) or
            (depth>0 and math.type(k)=="integer" and k>0),"invalid field name")
        local name=prefix..k
        if type(v)=="table" and v.Children then
            flatten(out,v.Children,name..".",depth+1)
        else
            if type(v)=="string" then v={Kind=v} end
            assert(type(v)=="table" and #out<2048,"invalid field definition")
            out[#out+1]={Name=name,Kind=v.Kind,Default=v.Default,Values=v.Values}
        end
    end
end

local function layout(declarations)
    local fields={}
    flatten(fields,declarations,"",0)
    table.sort(fields,function(a,b) return a.Name<b.Name end)
    return fields
end
function M.Component(d)
    assert(not sealed and type(d.Name)=="string")
    local fields=layout(d.Fields)
    assert(#fields>0 or d.Tag==true,"empty component must be a tag")
    components[#components+1]={Name=d.Name,Version=d.Version or 1,Fields=fields}
    return d.Name
end
function M.Tag(name) return M.Component{Name=name,Fields={},Tag=true} end
function M.NativeComponent(name) return name end

function M.Replication(d)
    assert(not sealed and type(d.Component)=="string" and type(d.Domains)=="table")
    replications[#replications+1]={Component=d.Component,Domains=d.Domains}
end
local function network(d)
    assert(not sealed and type(d.Name)=="string")
    commands[#commands+1]={Name=d.Name,Id=d.Id,Version=d.Version==nil and 1 or d.Version,
        Direction=d.Direction,Fields=layout(d.Fields)}
    return d.Name
end

function M.NetworkCommand(d)
    assert(d.Direction==M.Direction.OwnerToAuthority,"invalid command direction")
    return network(d)
end
function M.NetworkEvent(d)
    assert(d.Direction and d.Direction~=M.Direction.OwnerToAuthority,"invalid event direction")
    return network(d)
end

function M.GameplayFeature(d)
    assert(not sealed and type(d.Name)=="string")
    local access=d.Access or d
    local callbacks, names = {}, {}
    for _,key in ipairs(phases) do
        if d[key]~=nil then
            assert(type(d[key])=="function",key.." must be callable")
            callbacks[key]=d[key]
            names[#names+1]=key
        end
    end
    handlers[#handlers+1]=callbacks
    features[#features+1]={Name=d.Name,Order=d.Order or 0,After=d.After,Before=d.Before,
        Read=access.Read,Write=access.Write,Commands=access.Commands,
        Execution=d.Execution,Handles=d.Handles,Observe=d.Observe,Events=d.Events,Emits=access.Emits,
        Structural=access.Structural,Replay=d.Replay,Phases=names}
    return d.Name
end
function __GameplaySeal()
    assert(not sealed)
    sealed=true
    return {Components=components,Features=features,Replications=replications,NetworkCommands=commands}
end

local Context={}
local function check(c)
    assert(c.live,"expired gameplay callback")
end
local function copy(value,depth)
    if type(value)~="table" then
        assert(type(value)~="function" and type(value)~="thread" and type(value)~="userdata",
            "expected ordinary values")
        return value
    end
    depth=depth or 0
    assert(depth<20,"recursive or deep value")
    local out={}
    for k,v in pairs(value) do
        assert(type(k)=="string" or math.type(k)=="integer","invalid data key")
        out[k]=copy(v,depth+1)
    end
    return out
end
local function append(c,op,id,key,value)
    check(c)
    if #c.actions>=c.actionLimit then host.overBudget() error("action budget exceeded") end
    c.actions[#c.actions+1]={op,id,key,copy(value)}
end
function Context:Spawn(set) append(self,"spawn",0,"",set) end
function Context:Destroy(id) append(self,"destroy",id,"",false) end
function Context:Add(id,name,data) append(self,"add",id,name,data or {}) end
function Context:Remove(id,name) append(self,"remove",id,name,false) end
function Context:Command(name,id,data) append(self,"command",id or 0,name,data or {}) end
function Context:Emit(name,id,data,observer)
    append(self,"emit",id,name,{Data=data or {},Observer=observer})
end
function Context:Submit(name,id,data) append(self,"submit",id,name,data or {}) end
function Context:IsOwner(id)
    check(self)
    return host.isOwner(id)
end
function Context:Resolve(object)
    check(self)
    return host.resolve(object)
end
function Context:Inspect(name,id,data)
    check(self)
    return host.inspect(name,id or 0,copy(data or {}))
end
function Context:Output(value)
    check(self)
    self.output=copy(value)
end

-- Writes are grouped by column. Repeated queries of the same row see staged values.
local function write(c,name,field,ids,index,value)
    check(c)
    assert(not c.dense[name],"cannot mix dense and sparse writes to a component")
    assert(ids[index] and value~=nil,"invalid field update")
    local group=c.dirty[name]
    if not group then group={} c.dirty[name]=group end
    local col=group[field]
    if not col then
        local packet={name,field,{},{}}
        c.patches[#c.patches+1]=packet
        col={rows=packet[3],values=packet[4],lookup={}}
        group[field]=col
    end
    local id=ids[index]
    local n=col.lookup[id]
    if not n then n=#col.rows+1 col.rows[n]=id col.lookup[id]=n end
    col.values[n]=copy(value)
end
local function read(c,name,field,ids,index,values)
    check(c)
    local group=c.dirty[name]
    local col=group and group[field]
    local n=col and col.lookup[ids[index]]
    local v=values[index]
    if n then v=col.values[n] end
    if type(v)~="table" then return v end
    -- Reject edits to a temporary vector. Assign the complete field to commit.
    return setmetatable({},{
        __len=function() return #v end,
        __index=v,
        __pairs=function() return next,v,nil end,
        __newindex=function() error("assign the complete vector field") end,
        __metatable=false
    })
end
local function row(c,name,ids,i,fields)
    return setmetatable({},{
        __index=function(_,key)
            return read(c,name,key,ids,i,assert(fields[key],"unknown field"))
        end,
        __newindex=function(_,key,v)
            assert(fields[key],"unknown field")
            write(c,name,key,ids,i,v)
        end,
        __metatable=false
    })
end
function Context:Get(id,name)
    check(self)
    assert(not self.dense[name],"query a dense output only once per phase")
    local fields=host.get(id,name)
    if fields then return row(self,name,{id},1,fields) end
end
local function columns(c,name,ids,fields,writable)
    local result={}
    for field,values in pairs(fields) do
        result[field]=setmetatable({},{
            __len=function() return #ids end,
            __index=function(_,i) return read(c,name,field,ids,i,values) end,
            __newindex=function(_,i,v)
                assert(writable,"read-only chunk")
                write(c,name,field,ids,i,v)
            end,
            __metatable=false
        })
    end
    return result
end
local function iterate(c,changed,bulk,...)
    check(c)
    local names={...}
    for _,name in ipairs(names) do
        assert(not c.dense[name],"query a dense output only once per phase")
    end
    local chunks=host.query(names,changed)
    local k,i=1,0
    if bulk then
        return function()
            check(c)
            local chunk=chunks[k]
            if not chunk then return end
            k=k+1
            local ids=chunk[1]
            local function edit(_,name,field)
                check(c)
                assert(not c.dirty[name] and (not c.dense[name] or c.dense[name]==chunks),
                    "mixed edits to the same component")
                for j,n in ipairs(names) do
                    if name==n then
                        local values=assert(chunk[j+1][field],"unknown dense field")
                        c.dense[name]=chunks
                        c.patches[#c.patches+1]={name,field,chunk[#chunk],values}
                        return values
                    end
                end
                error("component outside query")
            end
            local function get(name,w)
                for j,n in ipairs(names) do
                    if name==n then return columns(c,name,ids,chunk[j+1],w) end
                end
                error("component outside query")
            end
            return {Count=#ids,Entities=ids,Edit=edit,Read=function(_,n) return get(n,false) end,
                Write=function(_,n) return get(n,true) end}
        end
    end
    local result={}
    return function()
        check(c)
        local chunk=chunks[k]
        if not chunk then return end
        i=i+1
        if i>#chunk[1] then k=k+1 i=1 chunk=chunks[k] end
        if not chunk then return end
        for j,n in ipairs(names) do result[j]=row(c,n,chunk[1],i,chunk[j+1]) end
        return chunk[1][i],table.unpack(result)
    end
end
function Context:Query(...) return iterate(self,false,false,...) end
function Context:QueryChunks(...) return iterate(self,false,true,...) end
function Context:QueryChanged(...) return iterate(self,true,false,...) end
function Context:ChangedChunks(...) return iterate(self,true,true,...) end

function __GameplayDispatch(index,phase,ctx,event,entity)
    ctx.live=true
    ctx.dirty,ctx.patches,ctx.actions,ctx.dense={},{},{},{}
    setmetatable(ctx,{__index=Context,__metatable=false})
    local callback=handlers[index][phase]
    local ok,result
    if phase=="OnChanged" then ok,result=pcall(callback,ctx,entity,event)
    elseif event then ok,result=pcall(callback,ctx,event)
    else ok,result=pcall(callback,ctx) end
    ctx.live=false
    if not ok then error(result,0) end
    local decision
    if phase=="OnCommand" then
        decision=result
        if decision~="Accept" then return {Decision=decision} end
    end
    assert(result~=false,phase.." rejected")
    return {Patches=ctx.patches,Actions=ctx.actions,Output=ctx.output,Decision=decision}
end
