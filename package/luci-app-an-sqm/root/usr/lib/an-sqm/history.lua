-- SPDX-License-Identifier: GPL-2.0-only
-- Sample only verified hardware byte counter banks. No FOE walk, packet
-- capture, device identifiers, flow keys or periodic writes to flash.
local D=require 'decimal'
local M={}
local banks={'pon','ethernet','down'}
local function slot(h) return 'h'..h%24 end
-- Driver totals survive changing the WAN and restarting the service.
-- Use only bindings added on this type of uplink and on LAN since
-- activation. This does not pair flows or prove packet growth.
function M.baseline(n,kind)
    if kind~='pon' and kind~='ethernet' then return end
    if not (n.attached and n.active and n.reported and type(n.paths)=='table') then return end
    local up,down=n.paths[kind],n.paths.down
    if not (up and down and up.binds and down.binds) then return end
    for i=1,8 do
        if not D.u64(up.binds[i]) or not D.u64(down.binds[i]) then return end
    end
    return {kind=kind,up=up.binds,down=down.binds}
end

function M.bindings(previous,n,kind)
    if type(previous)~='table' or previous.kind~=kind then return end
    local current=M.baseline(n,kind)
    if not current then return end
    local totals={kind=kind,up='0',down='0'}
    for _,dir in ipairs({'up','down'}) do
        if type(previous[dir])~='table' then return end
        for i=1,8 do
            local delta=D.delta(previous[dir][i],current[dir][i])
            if not delta then return end
            totals[dir]=D.plus(totals[dir],delta)
        end
    end
    return totals
end

local function vector(v)
    if type(v)~='table' or #v~=24 then return end
    for i=1,24 do if not D.u64(v[i]) then return end end
    return v
end
local function sample(n)
    if not (n.active and n.attached and n.reported and n.hit_capable and
            n.metrics_complete and type(n.paths)=='table' and type(n.uptime)=='number' and n.uptime>0) then return end
    local t={}
    for _,bank in ipairs(banks) do
        local b=n.paths[bank] and n.paths[bank].bytes
        if not b then return end
        for q=1,8 do
            if not D.u64(b[q]) then return end
            t[#t+1]=b[q]
        end
    end
    return t
end
local function valid(b,h)
    return type(b)=='table' and b.hour==h and type(b.samples)=='number' and
           b.samples>0 and b.samples<=3600 and vector(b.bytes)
end
local function table_or_empty(t) return type(t)=='table' and t or {} end

-- Monotonic time validates the wall clock. Keep holes distinct from idle
-- traffic. A WAN or policy restart starts a new baseline. On an NTP step
-- clear old bins rather than attribute them to a different hour.
function M.record(data,now,cycle,n)
    data=table_or_empty(data)
    local previous=table_or_empty(data.prev)
    local uptime=n.uptime
    local values=sample(n)
    local h=math.floor(now/3600)
    local bins={}
    for t=h-23,h do
        local k=slot(t)
        local b=table_or_empty(data.bins)[k]
        if valid(b,t) then bins[k]=b end
    end
    local result={bins=bins}
    if not values then return result end
    result.prev={time=now,uptime=uptime,cycle=cycle,bytes=values,rewind=n.counter_rewind}
    if type(previous.time)~='number' or type(previous.uptime)~='number' then return result end
    local elapsed=uptime-previous.uptime
    if elapsed<0 or now<previous.time or math.abs(now-previous.time-elapsed)>4 then
        result.bins={}
        return result
    end
    if previous.cycle~=cycle or elapsed<=0 or elapsed>180 or
        previous.rewind~=n.counter_rewind or not vector(previous.bytes) then return result end
    local k=slot(h)
    local old=bins[k]
    local b={hour=h,samples=old and old.samples+1 or 1,bytes={}}
    for i=1,24 do
        local delta=D.delta(previous.bytes[i],values[i])
        if not delta then return result end
        b.bytes[i]=old and D.plus(old.bytes[i],delta) or delta
        if not D.u64(b.bytes[i]) then return result end
    end
    bins[k]=b
    return result
end

-- Use router-local labels. Always return 24 slots, without filling
-- unobserved hours with zero byte readings.
function M.view(data,now)
    data=table_or_empty(data)
    local h=math.floor(now/3600)
    local out={hours={},samples=0}
    for t=h-23,h do
        local row={label=os.date('%m-%d %H:%M',t*3600)}
        local b=table_or_empty(data.bins)[slot(t)]
        if valid(b,t) then
            row.samples=b.samples
            out.samples=out.samples+b.samples
            for j,key in ipairs(banks) do
                row[key]={unpack(b.bytes,j*8-7,j*8)}
            end
        end
        out.hours[#out.hours+1]=row
    end
    local last=table_or_empty(data.prev).time
    if type(last)=='number' and last<=now and last>now-86400 then
        out.last=os.date('%m-%d %H:%M:%S',last)
        out.stale=now-last>180
    end
    return out
end
-- Keep a small, volatile record of confirmed bypass / parser fallback
-- intervals. A listener observation describes the end of the interval.
-- No hosts, connection identifiers, application names or payloads.
local function packets(n)
    return type(n)=='number' and n>=0 and n<9007199254740992 and n==math.floor(n)
end
local listeners={absent=true,bound=true,unknown=true,mismatch=true}
function M.q4_items(state)
    local result={}
    for _,e in ipairs(table_or_empty(table_or_empty(state).items)) do
        if type(e)=='table' and packets(e.bypass) and packets(e.fallback)
          and e.bypass+e.fallback>0 and listeners[e.listener]
          and (e.kind=='pon' or e.kind=='ethernet' or e.kind=='unknown')
          and type(e.at)=='string' and e.at:match('^%d%d%-%d%d %d%d:%d%d:%d%d$') then
            result[#result+1]={bypass=e.bypass,fallback=e.fallback,kind=e.kind,at=e.at,
                listener=e.listener,waiting=packets(e.waiting) and e.waiting or nil}
            if #result==8 then break end
        end
    end
    return result
end
function M.q4_update(state,epoch,kind,now,bypass,fallback,nfq,id)
    if not packets(bypass) or not packets(fallback) then return end
    local prev=table_or_empty(state)
    local b,f=bypass,fallback
    if prev.epoch==epoch then
        if not (packets(prev.bypass) and packets(prev.fallback)) then
            return {epoch=epoch,bypass=b,fallback=f,items=M.q4_items(prev)}
        end
        if b==prev.bypass and f==prev.fallback then return end
        b,f=b-prev.bypass,f-prev.fallback
    end
    local out={epoch=epoch,bypass=bypass,fallback=fallback,items=M.q4_items(prev)}
    -- An external reset or a counter rewind starts a new baseline.
    if b<0 or f<0 or b+f==0 then return out end
    local peer=nfq.main or {}
    local listener,waiting='unknown'
    if nfq.available then
        if peer.bound==false then listener='absent'
        elseif peer.bound then
            listener=id and id~=peer.id and 'mismatch' or 'bound'
            if packets(peer.waiting) then waiting=peer.waiting end
        end
    end
    table.insert(out.items,1,{at=os.date('%m-%d %H:%M:%S',now),kind=kind or 'unknown',
        bypass=b,fallback=f,listener=listener,waiting=waiting})
    out.items[9]=nil
    return out
end
return M
