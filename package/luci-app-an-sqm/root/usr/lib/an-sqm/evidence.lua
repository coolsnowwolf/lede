-- SPDX-License-Identifier: GPL-2.0-only
local R=require 'runtime'
local policy=require 'policy'
local nix=require 'nixio'
local json=require 'luci.jsonc'
local E={}

-- Same byte order as packet_read(). Products stay below 2^53. CT IDs
-- are opaque hex strings, never converted through Lua 5.1 tonumber.
local function mix(h,n)
    return (h*65599+n)%4294967296
end
local function endpoint(h,s)
    local ip,port=s:match('^%[([%x:]+)%]:(%d+)$')
    if ip then
        for group in policy.address(ip):gmatch('[^:]+') do
            local n=tonumber(group,16)
            h=mix(mix(h,math.floor(n/256)),n%256)
        end
    else
        ip,port=s:match('^([%d%.]+):(%d+)$')
        ip=policy.address(ip)
        for _=1,10 do h=mix(h,0) end
        h=mix(mix(h,255),255)
        for n in ip:gmatch('%d+') do h=mix(h,tonumber(n)) end
    end
    return h,tonumber(port)
end
local function fingerprint(pair)
    local proto,src,dst,translated=pair:match('^(%a+)/([^/]+)/([^/]+)/[^/]+/([^/]+)$')
    -- Forward is after DNAT, so do not guess for a changed destination.
    if not src or dst~=translated then return end
    local h,a=endpoint(proto=='tcp' and 6 or 17,src)
    local hash,b=endpoint(h,dst)
    return mix(mix(hash,a),b)
end
local function same(live,expect)
    return live and live.ct_metadata and live.token==expect.token and live.reset_id==expect.reset_id and
           live.queue_id==expect.queue_id
end
local function request(live)
    local nonce=assert(R.read('/proc/sys/kernel/random/uuid')):match('^[%x%-]+')
    assert(nonce and #nonce==36)
    local tmp=R.run..'links.'..nonce
    R.write(tmp,nonce..'\n')
    if not os.rename(tmp,R.run..'links.req') then
        os.remove(tmp)
        error('无法请求分类判定快照',0)
    end
    local header=nonce..' '..live.token..' '..(live.reset_id~='' and live.reset_id or '-')..'\n'
    for _=1,16 do
        nix.nanosleep(0,40000000)
        local f=io.open(R.run..'links','r')
        if f then
            local prefix=f:read(#header)
            if prefix==header then
                local text=f:read(1048577) or ''
                f:close()
                assert(#text<=1048576 and (#text==0 or text:sub(-1)=='\n'),'分类判定快照不完整')
                return text
            end
            f:close()
        end
    end
    error('分类判定快照超时或策略已更新，请重试',0)
end
function E.parse(text)
    local entries={}
    local size=0
    for line in text:gmatch('[^\n]+') do
        local key,fp,ms,q,method,id,category,proto,base,origin,rule,section,ordinal,ech,label=line:match(
            '^(%x+) (%d+) (%d+) ([0-7]) ([0-7]) (%d+) (%d+) ([%l%d]+) ([0-7]) ([0-2]):(%d+) ([0-3]):(%d+) ([01]) (".*")$')
        assert(key and #key==8 and key~='00000000' and not entries[key] and size<4096 and
               #ms<=15 and #fp<=10 and tonumber(fp)<=4294967295 and #label<=162 and
               #id<=5 and tonumber(id)<=65535 and #category<=2 and tonumber(category)<=12 and
               #proto<=16 and #rule<=4 and tonumber(rule)<=2048 and #ordinal<=3 and tonumber(ordinal)<=512 and
               (origin=='0')==(rule=='0') and (section=='0')==(ordinal=='0') and (section~='0' or base==q),
               '分类判定记录无效')
        entries[key]={fp=tonumber(fp),ms=tonumber(ms),q=tonumber(q),method=tonumber(method),
                      id=tonumber(id),category=tonumber(category),label=label,
                      reason={proto=proto,base=tonumber(base),origin=tonumber(origin),rule=tonumber(rule),
                              section=tonumber(section),ordinal=tonumber(ordinal),ech=ech=='1'}}
        size=size+1
    end
    return entries
end
function E.collect(n)
    local live=R.object(R.run..'l7.json')
    assert(n.active and n.reported and live and live.token and live.queue_id and live.uptime and
           math.abs(n.uptime-live.uptime)<6,'请先启用 AN 智能 SQM 并检查分类器状态')
    assert(live.ct_metadata,'未获取连接标识，请检查 nf_conntrack_netlink，硬件调度不受影响')
    return {entries=E.parse(request(live)),live=live}
end
function E.check(snapshot)
    local n=R.npu()
    assert(n.active and n.attached and n.reported and same(R.object(R.run..'l7.json'),snapshot.live),
           '读取时硬件或分类策略已变化，请重新获取快照')
end
function E.lookup(snapshot,row,pair,fields)
    if not snapshot or not pair then return end
    local item=snapshot.entries[fields.ctid]
    local created=fields.created_ms
    if not item or item.q~=row.queue or not created or #created>15 or not created:match('^%d+$') then return end
    local delta=tonumber(created)-item.ms
    if delta<0 or delta>30000 then return end
    local ok,fp=pcall(fingerprint,pair)
    if not ok or fp~=item.fp then return end
    if not item.name then item.name=json.parse(item.label) end
    if type(item.name)~='string' or item.name=='' then return end
    return {id=item.id,name=item.name,category=item.category,method=item.method,q=item.q,reason=item.reason}
end
return E
