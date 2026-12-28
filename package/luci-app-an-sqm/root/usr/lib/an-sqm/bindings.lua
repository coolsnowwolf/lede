-- SPDX-License-Identifier: GPL-2.0-only
local R=require 'runtime'
local policy=require 'policy'
local E=require 'evidence'
local B={}
-- Keep the decimal counters exact through Lua 5.1, json-c and JavaScript.
local plus=require('decimal').plus
-- Normalize to the client -> peer direction. The reply's WAN destination
-- is not a LAN client. Require the driver's verified translated tuple for
-- both IPv4 legs. Native IPv6 uses the reversed original tuple on replies.
local function endpoints(row,fields)
    local src,dst=fields.orig:match('^([^>]+)%->(.+)$')
    if not src then return end
    local v6=src:sub(1,1)=='['
    local post_src,post_dst
    if v6 then
        if fields.xlate then return end
        post_src,post_dst=src,dst
    else
        post_src,post_dst=(fields.xlate or ''):match('^([^>]+)%->(.+)$')
        if not post_src then return end
    end
    local pattern=v6 and '^%[([%x:]+)%]:(%d+)$' or '^(%d+%.%d+%.%d+%.%d+):(%d+)$'
    for _,part in ipairs({src,dst,post_src,post_dst}) do
        local ip,port=part:match(pattern)
        if not ip or #ip>39 or #port>5 or tonumber(port)>65535 then return end
    end
    if row.dir=='down' then src,dst,post_src,post_dst=post_dst,post_src,dst,src end
    row.client=src:match(pattern)
    -- Match the full pair. Include NAT addresses AND translated ports.
    return table.concat({row.proto,src,dst,post_src,post_dst},'/')
end

-- The general debugfs "bind" dump contains unrelated traffic. This
-- private view already checked the tuple, slot generation and egress.
local function decode(line,n)
    local id=line:match('^(%x+) BND ')
    if not id or #id>8 then return end
    local fields={}
    for k,v in line:gmatch('([%w_]+)=([^%s]+)') do fields[k]=v end
    local q,qid,ds,ch=tonumber(fields.queue),tonumber(fields.qid),tonumber(fields.dscp),tonumber(fields.channel)
    local gen,idx=tonumber(fields.generation),tonumber(fields.ifindex)
    if not (gen and gen>0 and gen<=4294967295 and gen%1==0 and
            idx and idx>0 and idx<=2147483647 and idx%1==0 and ch and ch>=0 and ch<32 and ch%1==0 and
            fields.qos=='1' and q and policy.dscp[q+1] and qid==7-q and policy.dscp[q+1]==ds and
            (fields.dir=='up' or fields.dir=='down') and
            (fields.path=='pon' or fields.path=='ethernet') and
            (fields.proto=='tcp' or fields.proto=='udp') and
            fields.orig and fields.orig:find('->',1,true) and
            (fields.counted=='0' or fields.counted=='1')) then return end
    local row={id=id,generation=gen,queue=q,qid=qid,channel=ch,dscp=ds,dir=fields.dir,
               path=fields.path,ifindex=idx,tuple=fields.orig,proto=fields.proto}
    if n.flowStats and n.hit_capable and fields.counted=='1' and
        R.u64(fields.packets) and R.u64(fields.bytes) then
        row.bytes,row.packets=fields.bytes,fields.packets
    end
    return row,endpoints(row,fields),fields
end

-- Stream the debugfs sequence once, without retaining a full FOE dump.
function B.scan(n,visit)
    assert(n.patched and n.v31 and n.attached,'请确认 AN7581 0.3.1 驱动补丁、NPU 和 debugfs 已启用')
    local f=assert(io.open(R.debug..'an_sqm_flows','r'),'无法读取 AN 智能 SQM 硬件绑定表')
    local ok,err=pcall(function()
        while true do
            local line,why=f:read('*l')
            assert(not why,why)
            if not line then break end
            local row,pair,fields=decode(line,n)
            if row then visit(row,pair,fields) end
        end
    end)
    f:close()
    if not ok then error(err,0) end
    assert(R.npu().attached,'读取过程中 NPU 连接已断开')
end

local function summary(n,apps)
    local per,rows={},{}
    local result={omitted=0,unattributed=0,rows=rows,
                  bound=0,counted=0,hit_capable=n.hit_capable}
    local snapshot=apps and E.collect(n)
    B.scan(n,function(row,pair,fields)
        result.bound=result.bound+1
        if row.bytes then result.counted=result.counted+1 end
        local key,app=row.client
        if apps then
            app=E.lookup(snapshot,row,pair,fields)
            key=app and table.concat({app.q,app.method,app.id,app.category,app.name},'/')
        end
        if not key then result.unattributed=result.unattributed+1; return end
        local t=per[key]
        if not t then
            -- Cap working memory on embedded devices. Report every omitted row.
            if #rows>=512 then result.omitted=result.omitted+1; return end
            t={bound=0,counted=0,up='0',down='0',total='0',packets='0',pon=0,ethernet=0}
            -- Individual decisions can differ within this group.
            if app then app.reason=nil; t.app=app else t.ip=row.client end
            t.key=key
            rows[#rows+1]=t
            per[key]=t
        end
        t.bound=t.bound+1
        if row.dir=='up' then t[row.path]=t[row.path]+1 end
        if row.bytes then
            t.counted=t.counted+1
            t[row.dir]=plus(t[row.dir],row.bytes)
            t.total=plus(t.total,row.bytes)
            t.packets=plus(t.packets,row.packets)
            t[row.dir..'_counted']=true
        end
    end)
    table.sort(rows,function(a,b)
        if #a.total~=#b.total then return #a.total>#b.total end
        if a.total~=b.total then return a.total>b.total end
        if a.bound~=b.bound then return a.bound>b.bound end
        return a.key<b.key
    end)
    if apps then
        E.check(snapshot)
        result.groups=#rows
    else result.addresses=#rows end
    for _,entry in ipairs(rows) do entry.key=nil end
    for i=#rows,129,-1 do result.omitted=result.omitted+rows[i].bound; rows[i]=nil end
    return result
end

function B.bind(filter)
    filter=filter or {}
    local offset=filter.offset
    if offset==nil then offset=0 end
    assert(type(offset)=='number' and offset>=0 and offset<=65536 and math.floor(offset)==offset,
           '无效的流表起点')
    assert(filter.dir==nil or filter.dir=='up' or filter.dir=='down','无效的流量方向')
    assert(filter.queue==nil or (type(filter.queue)=='number' and policy.dscp[filter.queue+1]),'无效的队列')
    local client=filter.client
    assert(client==nil or (type(client)=='string' and #client<=39 and client:match('^[%x:.]+$')),'无效的内网地址')
    local search=filter.search
    if search==nil then search='' end
    assert(type(search)=='string' and #search<=128,'无效的筛选词')
    search=search:lower()
    if filter.verify~=nil then
        assert(filter.verify==true and not filter.queue and not filter.app and not filter.dir and not filter.clients and
               not filter.applications and not filter.annotate and search=='' and offset==0,'双向核验仅接受终端 IP')
        return require('verification').read(client)
    end
    -- The terminal list and the driver may compress IPv6 differently.
    -- Keep substring search, but also compare any complete IPv6 literal
    -- against the client and both endpoints of the displayed tuple.
    local target=client
    if client and client:find(':',1,true) then target=policy.address(client) end
    local literal
    if search:find(':',1,true) then
        local ok,ip=pcall(policy.address,search:match('^%[(.*)%]$') or search)
        if ok then literal=ip end
    end
    local function matches_ip(text,wanted)
        if not text then return false end
        if text==wanted then return true end
        if not text:find(':',1,true) then return false end
        local ok,ip=pcall(policy.address,text)
        return ok and ip==wanted
    end
    local function matches_search(row)
        if search=='' or row.tuple:lower():find(search,1,true) or
           (row.client or ''):lower():find(search,1,true) then return true end
        if literal then
            if matches_ip(row.client,literal) then return true end
            for endpoint in row.tuple:gmatch('%[([%x:]+)%]') do
                if matches_ip(endpoint,literal) then return true end
            end
        end
        return false
    end
    local n=R.npu()
    for _,field in ipairs({'clients','applications','annotate'}) do
        assert(filter[field]==nil or type(filter[field])=='boolean','无效的硬件快照参数')
    end
    local app=filter.app
    if app~=nil then
        assert(filter.annotate and not filter.clients and not filter.applications and
               type(app)=='table' and type(app.name)=='string' and #app.name>0 and #app.name<=80 and
               type(app.id)=='number' and type(app.method)=='number' and type(app.category)=='number' and
               type(app.q)=='number' and policy.dscp[app.q+1],'无效的应用匹配条件')
    end
    if filter.clients or filter.applications then
        assert(not (filter.clients and filter.applications) and not filter.annotate and
               not client and not filter.dir and not filter.queue and offset==0 and search=='','汇总不接受其他流表筛选条件')
        return summary(n,filter.applications)
    end
    local result={rows={},bound=0,npu=n,qids={0,0,0,0,0,0,0,0},up=0,down=0,pon=0,eth=0,
                  matched=0,offset=offset,limit=64,counted=0}
    local snapshot
    if filter.annotate then
        local ok,info=pcall(E.collect,n)
        if ok then snapshot=info else result.annotation_error=tostring(info):gsub('^/usr/lib/an%-sqm/[%w%.]+:%d+: ','') end
    end
    if app then assert(snapshot,result.annotation_error) end
    B.scan(n,function(row,pair,fields)
        result.bound=result.bound+1
        result[row.dir]=result[row.dir]+1
        if row.dir=='up' then
            local key=row.path=='pon' and 'pon' or 'eth'
            result[key]=result[key]+1
        end
        if row.bytes then result.counted=result.counted+1 end
        local i=row.qid+1
        result.qids[i]=result.qids[i]+1
        if (not target or matches_ip(row.client,target)) and
           (not filter.dir or filter.dir==row.dir) and
           (not filter.queue or filter.queue==row.queue) and matches_search(row) then
            if app then
                row.app=E.lookup(snapshot,row,pair,fields)
                if not row.app then return end
                for _,k in ipairs({'id','name','method','category','q'}) do
                    if row.app[k]~=app[k] then return end
                end
            end
            result.matched=result.matched+1
            if result.matched>offset and #result.rows<result.limit then
                if snapshot and not app then row.app=E.lookup(snapshot,row,pair,fields) end
                result.rows[#result.rows+1]=row
            end
        end
    end)
    if snapshot then E.check(snapshot) end
    return result
end
return B
