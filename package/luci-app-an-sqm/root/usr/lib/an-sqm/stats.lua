-- SPDX-License-Identifier: GPL-2.0-only
local R=require 'runtime'
local json=require 'luci.jsonc'
local policy=require 'policy'
local S={}
local history=require 'history'
local hourfile=R.run..'hw-hours'
function S.history()
    return history.view(R.transient(hourfile),os.time())
end
local function records(cmd)
    local raw=R.capture('nft -j '..cmd)
    if not raw then error('读取 nft 计数失败',0) end
    return assert(json.parse(raw)).nftables
end
local function sort(a,b)
    if a.bytes==b.bytes then return a.name<b.name end
    return a.bytes>b.bytes
end
local function clients()
    local all={}
    for _,key in ipairs({'up','down'}) do
        for _,v in ipairs({4,6}) do
            for _,entry in ipairs(records('list set inet an_sqm '..key..v)) do
                if entry.set then
                    for _,row in ipairs(entry.set.elem or {}) do
                        local e=row.elem
                        if e and e.counter and type(e.val)=='string' then
                            local h=all[e.val] or {up=0,down=0,ip=e.val}
                            h[key]=e.counter.bytes or 0
                            all[e.val]=h
                        end
                    end
                end
            end
        end
    end
    return all
end
-- Ephemeral per-address hourly buckets. Wall clock jumps and counter resets
-- start new deltas. No periodic writes to router flash.
function S.sample()
    local p=R.active()
    if not p or not R.healthy(p) then return {ok=false} end
    local time=os.time()
    local counters=history.record(R.transient(hourfile),time,p.c.cycle,R.npu())
    R.write(hourfile..'.tmp',json.stringify(counters))
    assert(os.rename(hourfile..'.tmp',hourfile))
    local now=math.floor(time/3600)
    local file=R.run..'hours'
    local data=R.transient(file) or {}
    local current=clients()
    for ip,h in pairs(data) do
        if h.last<now-23 or h.last>now then data[ip]=nil end
    end
    local count=0
    for _ in pairs(data) do count=count+1 end
    for ip,h in pairs(current) do
        local rec=data[ip]
        if rec or count<1024 then
            if not rec then count=count+1; rec={buckets={}} end
            local idx=now%24+1
            -- String keys keep sparse slots independent of Lua JSON array heuristics.
            local k='h'..idx
            local bucket=rec.buckets[k]
            if not bucket or bucket.time~=now then bucket={time=now,bytes=0} end
            for _,key in ipairs({'up','down'}) do
                local prev=rec[key] or 0
                if rec.cycle~=p.c.cycle or prev>h[key] then prev=0 end
                bucket.bytes=bucket.bytes+h[key]-prev
                rec[key]=h[key]
            end
            rec.cycle=p.c.cycle
            rec.buckets[k]=bucket
            rec.last=now
            data[ip]=rec
        end
    end
    R.write(file..'.tmp',json.stringify(data))
    assert(os.rename(file..'.tmp',file))
    return {ok=true}
end
local function terminals()
    local labels,macs,rows={},{},{}
    for line in (R.read('/tmp/dhcp.leases') or ''):gmatch('[^\n]+') do
        local mac,ip,host=line:match('^%S+%s+(%S+)%s+(%S+)%s+(%S+)')
        if ip then
            if host~='*' then labels[ip]=host end
            if #mac==17 then macs[ip]=mac end
        end
    end
    local history=R.transient(R.run..'hours') or {}
    local now=math.floor(os.time()/3600)
    for ip,h in pairs(clients()) do
        h.name=labels[ip] or ip
        h.mac=macs[ip]
        h.bytes=h.up+h.down
        h.hours={}
        local rec=history[ip]
        for t=now-23,now do
            local b=rec and rec.buckets['h'..(t%24+1)]
            h.hours[#h.hours+1]=(b and b.time==t) and b.bytes or 0
        end
        rows[#rows+1]=h
    end
    table.sort(rows,sort)
    local total=#rows
    for i=total,129,-1 do rows[i]=nil end
    return rows,total
end
function S.probe(req)
    assert(type(req.wan)=='string' and type(req.lan)=='string','接口参数缺失')
    local p={wan=policy.device(assert(R.wan(req.wan),'逻辑 WAN 尚未就绪')),
             lan=policy.device(req.lan),c={uplink=req.uplink or 'auto'}}
    assert(p.wan~=p.lan,'LAN 和 WAN 设备不能相同')
    assert(p.c.uplink=='pon' or p.c.uplink=='ethernet' or p.c.uplink=='auto','无效的接入方式')
    local offload,reason,path=R.flows(p)
    return {path=path,offload=offload,offload_reason=reason}
end
-- These are direct 32-bit QDMA counters for all traffic using the
-- channel. They cannot be attributed to an application or a FOE. Group
-- shared channels once and never map T-CONT / LLID > 3 modulo four.
function S.channels(path)
    if not (path and path.ready and path.outputs) then return end
    local counters={}
    local raw=R.read(R.debug..'an_sqm_channels') or ''
    for line in raw:gmatch('[^\n]+') do
        local q,c,cpu,fwd=line:match('^([01]) ([0-3]) (%d+) (%d+)$')
        if not q or not R.u64(cpu) or not R.u64(fwd) or
           tonumber(cpu)>4294967295 or tonumber(fwd)>4294967295 then return end
        local key=q..'/'..c
        if counters[key] then return end
        counters[key]={cpu=tonumber(cpu),fwd=tonumber(fwd)}
    end
    if not next(counters) then return end
    local groups,rows={},{}
    local function add(d,role)
        local key=d.qdma..'/'..d.channel
        local x=groups[key]
        if not x then
            x=counters[key] or {}
            x.qdma,x.channel,x.role=d.qdma,d.channel,role
            x.devices={}
            groups[key]=x
            rows[#rows+1]=x
        elseif x.role~=role then x.role='shared' end
        x.devices[#x.devices+1]=d.dev
    end
    add(path,'up')
    for _,d in ipairs(path.outputs) do if d.covered then add(d,'down') end end
    return rows
end
function S.status()
    local p=R.active()
    local cfg,migrate=R.config()
    local auto=R.wan(cfg.wan)
    local probe=p or (auto and {wan=auto,lan=cfg.lan,c=cfg})
    local flow,reason,path=R.flows(probe)
    local r={running=false,offload=flow,offload_reason=reason,path=path,npu=R.npu(),problem=R.read(R.run..'error'),
             auto=auto,queues={},apps={},clients={},rules=0,domains=0,total=0,bypass=0,parse_fallback=0,nfq=R.nfq(p and p.c.dns)}
    r.q4_events=history.q4_items(R.transient(R.run..'q4-events'))
    r.db,r.db_error=R.inspect()
    if migrate then r.problem='检测到 0.1 旧配置。已暂停启用，保存前请备份旧文件并重新设置终端、时段和整形参数。' end
    if not p then return r end
    r.counter_epoch=(p.c.cycle or '')..'/'..(R.read(R.run..'counter-epoch') or '')
    local why
    r.l7=R.transient(R.run..'l7.json') or {}
    r.running,why=R.healthy(p,r.nfq,r)
    if r.running and not R.matches(cfg,p) then
        r.running=false
        why='已保存配置和运行中的策略不一致，等待重新应用'
    end
    r.policy={times=#p.times,hosts=#p.hosts,maps=#p.maps,revision=p.c.revision}
    r.mode=p.c.mode
    r.lan,r.wan=p.lan,p.wan
    r.rules,r.domains=#p.rules,#p.domains
    r.dirs=p.dirs
    r.weights=policy.percent(p.weights)
    r.apps=r.l7.apps or {}
    local profiles=r.l7.profiles or {}
    r.l7.apps=nil
    r.l7.profiles=nil
    if not r.running then
        r.problem=why or r.problem or '未通过 NPU、硬件分载、整形或七层引擎检查，请检查接口和驱动'
        return r
    end
    r.session_binds=history.bindings(p.c.start_binds,r.npu,path.kind)
    r.channels=S.channels(path)
    for i=1,8 do r.queues[i]={up=0,down=0,packets=0} end
    for _,row in ipairs(records('list counters table inet an_sqm')) do
        local c=row.counter
        if c and c.table=='an_sqm' then
            local dir,q=c.name:match('^(%a+)q([0-7])$')
            if q then
                local d=r.queues[tonumber(q)+1]
                d[dir]=c.bytes
                d.packets=d.packets+c.packets
            elseif c.name=='bypass' then r.bypass=c.packets
            elseif c.name=='parse_fallback' then r.parse_fallback=c.packets end
        end
    end
    r.clients,r.total=terminals()
    for _,h in ipairs(r.clients) do h.applications=profiles[h.ip] end
    return r
end
function S.bind(filter)
    return require('bindings').bind(filter)
end
return S
