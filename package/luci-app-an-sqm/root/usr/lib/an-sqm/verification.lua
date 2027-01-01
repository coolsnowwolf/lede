-- SPDX-License-Identifier: GPL-2.0-only
-- Shared by the CLI and LuCI. Pair both directions locally, before any
-- sorting or truncation. The controller exports no endpoints or CT ids.
local policy=require 'policy'
local R=require 'runtime'
local E=require 'evidence'
local V={}
V.alarms={'hw_error','hw_partial','bind_fail','bind_unverified','counter_rewind','pon_unmapped'}
local function epoch(p)
    local c=p.c
    return table.concat({assert(c.cycle),assert(c.path_key),assert(c.revision)},'|')
end
function V.sample(requested,queue,ip,previous,annotate)
    local p=assert(R.active(),'请先启用 AN 智能 SQM')
    local key=epoch(p)
    local ready,why=R.healthy(p)
    assert(ready,why or '当前运行状态无法核验')
    local state,_,path=R.flows(p)
    assert(state=='hardware' and path.ready and path.key==p.c.path_key,'未确认当前硬件分载出口')
    assert(requested=='auto' or requested==path.kind)
    local n=R.npu()
    assert(n.active and n.reported and n.l7 and n.metrics_complete and n.uptime>0,'请确认 NPU 连接和驱动诊断计数')
    local out={key=key,kind=path.kind,n=n,rows={},size=0}
    if annotate and not n.hit_capable then return out end
    local snapshot=annotate and E.collect(n)
    local lan={}
    for _,d in ipairs(path.outputs) do
        if d.covered then lan[d.idx]=d.channel end
    end
    -- Hold only a bounded set of candidates. Ignore new connections in
    -- the second pass so they cannot evict earlier samples.
    require('bindings').scan(n,function(row,pair,fields)
        if not pair or (previous and not previous.rows[pair]) then return end
        if ip and (not row.client or policy.address(row.client)~=ip) then return end
        local up=row.dir=='up'
        local correct=up and row.path==path.kind and row.ifindex==path.idx and row.channel==path.channel
            or not up and row.path=='ethernet' and lan[row.ifindex]==row.channel
        local f=out.rows[pair]
        if not f then
            if out.size>=512 then out.limited=true; return end
            f={}
            out.rows[pair]=f
            out.size=out.size+1
        end
        if not correct or f[row.dir] or (queue and row.queue~=queue) then f.invalid=true; return end
        local ct,created=fields.ctid,fields.created_ms
        -- Both FOE legs must refer to the very same conntrack object.
        -- Each leg may have a different bind time, but it must not change
        -- between samples. All identifiers remain local to this check.
        if not ct or #ct~=8 or not ct:match('^%x+$') or ct=='00000000' or
           (f.ct and f.ct~=ct) or not R.u64(created) or created=='0' then
            f.invalid=true; return
        end
        if snapshot then row.app=E.lookup(snapshot,row,pair,fields) end
        f.ct=ct
        row.created=created
        f[row.dir]=row
    end)
    if snapshot then
        E.check(snapshot)
        local l=snapshot.live
        out.engine=table.concat({l.token,l.queue_id,l.reset_id or ''},'/')
    end
    local current=assert(R.active())
    assert(key==epoch(current) and R.healthy(current),'核验中配置或出口已改变')
    return out
end
function V.complete(f)
    return f and not f.invalid and f.up and f.down and f.up.id~=f.down.id and f.up.queue==f.down.queue
end

-- Two independent reads keep rpcd responsive and require no stored
-- history. Slot generations distinguish a reused hardware hash.
local function identity(row)
    return table.concat({row.id,row.generation,row.ifindex,row.channel,row.created},'/')
end
function V.read(client)
    local ip=client and policy.address(client)
    local s=V.sample('auto',nil,ip,nil,true)
    local r={kind=s.kind,available=s.n.hit_capable,at=s.n.uptime,paired=0,unlinked=0,
             limited=s.limited or false,uncounted=0,rows={}}
    if not r.available then return r end
    r.epoch=s.key..'/'..s.engine
    local warnings={}
    for _,k in ipairs(V.alarms) do
        local v=s.n[k]
        assert(v and v>=0 and v<9007199254740992 and v%1==0,'硬件诊断计数无效')
        warnings[#warnings+1]=('%.0f'):format(v)
    end
    r.warnings=table.concat(warnings,'/')
    for _,f in pairs(s.rows) do
        if V.complete(f) then
            r.paired=r.paired+1
            local a,b=f.up,f.down
            local app=a.app
            if not a.bytes or not b.bytes then
                r.uncounted=r.uncounted+1
            elseif not app or not app.reason or not b.app or app.reason~=b.app.reason then
                r.unlinked=r.unlinked+1
            else
                local key=identity(a)..'/'..identity(b)
                r.rows[#r.rows+1]={key=key,q=a.queue,method=app.method,id=app.id,name=app.name,
                    up=a.bytes,down=b.bytes,tx=a.packets,rx=b.packets}
            end
        end
    end
    table.sort(r.rows,function(a,b)return a.key<b.key end)
    if #r.rows>64 then r.limited=true end
    for i=#r.rows,65,-1 do r.rows[i]=nil end
    return r
end
return V
