-- SPDX-License-Identifier: GPL-2.0-only
local json=require 'luci.jsonc'
local policy=require 'policy'
local topology=require 'topology'
local nix=require 'nixio'
local fs=require 'nixio.fs'
local R={run='/var/run/an-sqm/',cfg='/etc/an-sqm/settings.json',
         param='/sys/module/airoha_eth/parameters/an_sqm',debug='/sys/kernel/debug/ppe/',
         db='/etc/an-sqm/oaf.db'}
local dir=R.run
function R.read(path)
    local f=io.open(path,'r')
    if not f then return nil end
    local s=f:read('*a')
    f:close()
    return s
end
function R.write(path,s)
    local f=assert(io.open(path,'w'))
    local ok,err=f:write(s)
    local closed,why=f:close()
    assert(ok,err)
    assert(closed,why)
end
local function atomic(path,s)
    local tmp=path..'.new'
    R.write(tmp,s)
    assert(os.rename(tmp,path))
end
local function save(path,object)
    atomic(path,json.stringify(object,true)..'\n')
end
function R.object(path)
    local s=R.read(path)
    if s then local obj=assert(json.parse(s),'配置文件无效 '..path); return obj end
end
-- Ephemeral diagnostics can be regenerated. A missing or truncated
-- heartbeat should trigger cleanup, not abort the health guard. Keep
-- persistent settings and ownership journals on the strict reader.
function R.transient(path)
    local ok,obj=pcall(R.object,path)
    if ok and type(obj)=='table' then return obj end
end
local function ok(status) return status==0 or status==true end
function R.capture(cmd)
    local f=assert(io.popen('('..cmd..') 2>/dev/null && printf "\\n__AN_OK__"'))
    local s=f:read('*a')
    f:close()
    return s:match('^(.*)\n__AN_OK__$')
end
function R.exec(cmd)
    local success=ok(os.execute('('..cmd..') >'..dir..'log 2>&1'))
    if not success then error(cmd..' 失败 '..(R.read(dir..'log') or ''):sub(1,400),0) end
end
function R.wan(selector)
    local name=policy.logical(selector or 'auto')
    if not name then return policy.device(selector) end
    local data=R.capture("ubus -t 2 call network.interface."..name.." status")
    local t=data and json.parse(data)
    -- A down or incomplete netifd status can still name the previous device.
    if type(t)=='table' and t.up==true and t.pending~=true and t.available~=false and
       pcall(policy.device,t.l3_device) then return t.l3_device end
    return nil
end
function R.path(p)
    return topology.describe(R,p)
end
-- Check explicit family, transport, interface and CT direction
-- constraints in the rules which add to ft. A routed flow can be
-- submitted on either leg. This is a prerequisite, never hit proof.
local function includes(m,name,number,wildcard)
    local rhs=m.right
    if type(rhs)=='table' then rhs=rhs.set or rhs else rhs={rhs} end
    if type(rhs)~='table' or #rhs==0 then return false end
    local hit=false
    for _,v in ipairs(rhs) do
        -- A named set or a more complex expression is not a list of
        -- known values. This applies to negative matches as well.
        if type(v)~='number' and (type(v)~='string' or v:sub(1,1)=='@') then return false end
        if v==name or (number and tonumber(v)==number) or
           (wildcard and type(v)=='string' and v:sub(-1)=='*' and name:sub(1,#v-1)==v:sub(1,-2)) then
            hit=true
        end
    end
    if m.op=='!=' then return not hit end
    return (m.op=='==' or m.op=='in') and hit
end
local function transport(rule,family,proto,path,reply)
    for _,expr in ipairs(rule.expr or {}) do
        local f,m=expr.flow,expr.match
        if f and f.op=='add' and (f.flowtable=='@ft' or f.flowtable=='ft') then return true end
        if m and type(m.left)=='table' then
            local meta=m.left.meta and m.left.meta.key
            local p=m.left.payload or {}
            if (p.protocol=='ip' and family~='ipv4') or (p.protocol=='ip6' and family~='ipv6') or
               (p.protocol=='tcp' and proto~='tcp') or (p.protocol=='udp' and proto~='udp') then
                return false
            end
            if path and (meta=='iifname' or meta=='oifname' or meta=='iif' or meta=='oif') then
                local lan=(meta=='iifname' or meta=='iif')~=reply
                local dev=lan and path.lan or path.wan
                local index=lan and path.lan_index or path.l3_index
                local byname=meta=='iifname' or meta=='oifname'
                if not dev or not includes(m,dev,not byname and index,byname) then return false end
            elseif path and m.left.ct and m.left.ct.key=='direction' then
                if not includes(m,reply and 'reply' or 'original',reply and 1 or 0) then return false end
            elseif m.left.ct and m.left.ct.key=='state' then
                -- nft JSON uses a plain array for a set of CT states.
                if not includes(m,'established',2) then return false end
            elseif meta=='nfproto' then
                if not includes(m,family,family=='ipv4' and 2 or 10) then return false end
            elseif meta=='l4proto' or (p.protocol=='ip' and p.field=='protocol') or
                   (p.protocol=='ip6' and p.field=='nexthdr') then
                if not includes(m,proto,proto=='tcp' and 6 or 17) then return false end
            else
                -- A port, address, mark or another unverified selector
                -- cannot prove general coverage of this LAN/WAN pair.
                return false
            end
        elseif not (expr.counter or expr.log) then
            -- Quotas, limits and other expressions can stop evaluation
            -- before the offload statement. Look for an independent rule.
            return false
        end
    end
    return false
end
local function hardware(p,path)
    -- nft 1.1.x omits the offload flag from its JSON flowtable dump.
    local info=R.capture('nft list flowtable inet fw4 ft') or ''
    if not info:match('\n%s*flags%s+offload%f[%W]') then
        return false,'未检测到 fw4 硬件流表，请先开启硬件流量分载'
    end
    if path and not path.ready then return false,path.reason end
    local obj=json.parse(R.capture('nft -j list chain inet fw4 forward') or '{}')
    local hook,covered=false,{}
    for _,entry in ipairs(obj and obj.nftables or {}) do
        local c=entry.chain
        if c and c.hook=='forward' and type(c.prio)=='number' then hook=c.prio>-145 and c.prio<145 end
        if entry.rule then
            for _,af in ipairs({'ipv4','ipv6'}) do
                for _,proto in ipairs({'tcp','udp'}) do
                    if transport(entry.rule,af,proto,path,false) or
                       (path and transport(entry.rule,af,proto,path,true)) then covered[af..proto]=true end
                end
            end
        end
    end
    if not hook then return false,'fw4 forward 链缺失或优先级冲突' end
    if not (covered.ipv4tcp and covered.ipv4udp and covered.ipv6tcp and covered.ipv6udp) then
        return false,'fw4 forward 未确认 flow add @ft 覆盖当前 LAN / WAN 的 IPv4、IPv6 TCP 和 UDP'
    end
    if not p then return true end
    local devices={}
    for name in (info:match('devices%s*=%s*{([^}]*)}') or ''):gmatch('[^,%s"]+') do
        devices[name]=true
    end
    local ok,why=topology.coverage(path,devices)
    if not ok then return false,why end
    return topology.verify(p,path)
end
function R.flows(p)
    local path=p and R.path(p)
    local ready,why=hardware(p,path)
    if ready then return 'hardware',nil,path end
    local flows=R.capture('nft list flowtables')
    if not flows then return 'unknown',why,path end
    if flows:match('flags%s+offload') then return 'unconfirmed',why,path end
    if flows:match('flowtable%s+') then return 'software',why,path end
    return 'none',why,path
end
function R.config()
    local c=assert(R.object(R.cfg),'缺少 '..R.cfg)
    if c.uplink==nil then c.uplink='auto' end
    if c.db==nil and c.dns==nil and c.maps==nil then
        -- Keep the legacy file intact until explicitly saved in the new UI.
        c.mode='ppe'; c.enabled=false
        c.dns=true; c.db=true; c.maps=''
        c.hosts=''; c.times=''; c.up=0; c.down=0
        return c,true
    end
    return c,false
end
local function uuid()
    return assert(R.read('/proc/sys/kernel/random/uuid')):match('[%x%-]+')
end
local daemon='/usr/sbin/an-sqm-l7d'
local function engine_text(p)
    return policy.engine(p,fs.stat(R.db)~=nil)
end
local function peer_id(id)
    return type(id)=='number' and id>0 and id<=4294967295 and id%1==0 and id or nil
end
local function engine(p)
    local id=uuid()
    local cfg=dir..'engine.cfg'
    local old=R.read(cfg)
    -- Losing the command file does not unbind existing listeners.
    -- Always send an explicit stop for an owned or pending installation.
    local peers={}
    if not p then
        -- Live diagnostics can disappear independently, especially under
        -- memory pressure. Only wait on a peer previously reported by us.
        local function remember(id)
            if peer_id(id) then peers[id]=true end
        end
        remember(tonumber(R.read(dir..'engine.peer') or ''))
        for _,file in ipairs({'l7.json','engine.ack'}) do
            local record=R.transient(dir..file)
            if record then remember(record.queue_id) end
        end
    end
    atomic(cfg,(p and 'run ' or 'stop ')..id..'\n'..(p and engine_text(p) or ''))
    if not p then
        -- nft has stopped admission. A missing process releases the
        -- sockets itself. Keep the journal if our listener is stuck.
        for _=1,12 do
            local ack=R.transient(dir..'engine.ack')
            if ack and ack.token==id and ack.ok==true and ack.queue_id==0 then return end
            nix.nanosleep(0,50000000)
        end
        if next(peers) then
            local q=R.nfq(true)
            assert(not q.available or not (peers[q.main.id] or peers[q.dns.id]),
                '七层引擎尚未释放分类队列，请稍后重试')
        end
        return
    end
    local message='七层引擎未响应，请检查 procd 和 kmod-nft-queue'
    for _=1,65 do
        nix.nanosleep(0,50000000)
        local ack=R.transient(dir..'engine.ack')
        if ack and ack.token==id then
            if ack.ok==true and peer_id(ack.queue_id) then
                -- Remember the last confirmed socket even when the
                -- heartbeat and the command reply are later unavailable.
                local ok,why=pcall(function()
                    atomic(dir..'engine.peer',tostring(ack.queue_id))
                    atomic(dir..'engine.applied',id)
                end)
                if ok then return end
                message='无法保存七层引擎确认记录 '..tostring(why)
                break
            end
            message=type(ack.message)=='string' and ack.message~='' and ack.message or
                '七层引擎未确认监听端口，请检查程序与内核版本'
            break
        end
    end
    atomic(cfg,old or ('stop '..uuid()..'\n'))
    error(message,0)
end
-- Include the full ZOAF header (including the body checksum) in
-- the polling cache key. A same-size in-place update can keep all
-- coarse stat fields. The health guard separately rechecks the body.
local function database_key(info)
    if not info or info.size<28 or info.size>524316 then return end
    local f=io.open(R.db,'rb')
    if not f then return end
    local h=f:read(28)
    f:close()
    if h and #h==28 then
        return table.concat({info.ino,info.size,info.mtime,nix.bin.b64encode(h)},'/')
    end
end
function R.inspect(refresh)
    local info=fs.stat(R.db)
    if not info then return end
    local key=database_key(info)
    local cache=not refresh and key and R.transient(dir..'database')
    if cache and cache.key==key and type(cache.db)=='table' and type(cache.db.queues)=='table'
      and #cache.db.queues==8 then return cache.db end
    local data=key and R.capture(daemon..' --inspect '..R.db)
    if data then
        local db=json.parse(data)
        if not db or key~=database_key(fs.stat(R.db)) then
            return nil,'读取期间 oaf.db 已改变，请稍后重试'
        end
        local tmp=dir..'database.'..uuid()
        R.write(tmp,json.stringify({key=key,db=db}))
        assert(os.rename(tmp,dir..'database'))
        return db
    end
    os.remove(dir..'database')
    return nil,'oaf.db 未通过 ZOAF 版本、长度、校验或规则检查'
end
-- Reserve a previous version on the same filesystem until the engine
-- accepts the new DB. Rollback must not allocate a second full database.
local function recover_db(replacing)
    local broken=false
    local backup=R.db..'.an-sqm-previous'
    if fs.stat(backup) then
        if not fs.stat(R.db) then
            assert(os.rename(backup,R.db))
        elseif R.capture(daemon..' --inspect '..R.db) then
            assert(os.remove(backup))
        elseif R.capture(daemon..' --inspect '..backup) then
            assert(os.rename(backup,R.db))
        elseif replacing then
            broken=true
        else
            error('oaf.db 和备份均未通过校验，已保留原文件，请上传有效规则库',0)
        end
        os.remove(dir..'database')
    end
    if fs.stat(R.db..'.an-sqm-new') then assert(os.remove(R.db..'.an-sqm-new')) end
    return broken
end
local function activate_database(tmp)
    R.exec(daemon..' --inspect '..tmp)
    local p=R.active()
    local previous,stage=R.db..'.an-sqm-previous',R.db..'.an-sqm-new'
    local broken=recover_db(true)
    R.write(stage,assert(R.read(tmp)))
    R.exec(daemon..' --inspect '..stage)
    local original,archive=previous,R.db..'.an-sqm-damaged-backup'
    if broken then
        -- Both copies failed. Only move them after the candidate has
        -- passed validation on flash. Do not overwrite earlier archives.
        previous=R.db..'.an-sqm-damaged-current'
        assert(not fs.stat(previous) and not fs.stat(archive),
               '请先移走上次保留的 oaf.db.an-sqm-damaged-* 文件再上传')
        assert(os.rename(original,archive))
    end
    local moved,swapped=false,false
    local changed,why=pcall(function()
        if fs.stat(R.db) then assert(os.rename(R.db,previous)); moved=true end
        assert(os.rename(stage,R.db))
        swapped=true
        os.remove(dir..'database')
        if p and p.c.db then engine(p) end
    end)
    if not changed then
        if moved then assert(os.rename(previous,R.db))
        elseif swapped then os.remove(R.db) end
        if broken then assert(os.rename(archive,original)) end
        os.remove(stage)
        os.remove(dir..'database')
        error('新数据库未生效，已恢复原文件。'..tostring(why),0)
    end
    if not broken then os.remove(previous) end
    local db,msg=R.inspect()
    assert(db,msg)
    if broken then db.archived=true end
    return db
end
-- rpcd exec plugins can truncate a single stdin transfer near 64 KiB.
-- Configuration and database transfers have independent staging and IDs.
function R.upload(req,config)
    local prefix=dir..(config and 'config-upload' or 'upload')
    local tmp,state=prefix..'.part',prefix..'.token'
    local limit=config and 1048576 or 524316
    assert(type(req)=='table','分块请求无效')
    local op=config and req.op or 'database'
    assert(not config or op=='check' or op=='apply','配置操作无效')
    assert(type(req.chunk)=='string' and #req.chunk>0 and
           #req.chunk<=32768 and #req.chunk%4==0 and type(req.last)=='boolean' and
           type(req.offset)=='number' and req.offset>=0 and req.offset<=limit and
           req.chunk:match('^[A-Za-z0-9%+/]+=*$') and not req.chunk:find('==='),
           '分块格式或大小有误')
    local data=nix.bin.b64decode(req.chunk)
    assert(data and #data>0 and nix.bin.b64encode(data)==req.chunk,'Base64 数据不完整')
    local token=req.token
    if req.offset==0 then
        assert(token=='','上传起点错误')
        token=uuid()
        atomic(state,token..'/'..op)
        R.write(tmp,'')
    end
    local stat=fs.stat(tmp)
    assert(type(token)=='string' and token..'/'..op==R.read(state) and stat and stat.size==req.offset,'分块乱序或上传已失效')
    local offset=req.offset+#data
    assert(offset<=limit,'超出分块容量')
    local f=assert(io.open(tmp,'ab'))
    assert(f:write(data)); assert(f:close())
    local result={token=token,offset=offset,ok=true}
    if req.last then
        os.remove(state)
        if config then
            local raw=R.read(tmp)
            os.remove(tmp)
            local c=assert(raw and json.parse(raw),'分块配置内容无效')
            if op=='apply' and c.enabled and c.db then recover_db() end
            result.result=R.change(op,c)
            return result
        end
        local ok,db=pcall(activate_database,tmp)
        os.remove(tmp)
        if not ok then error(db,0) end
        result.db=db
    end
    return result
end
function R.import()
    local tmp=dir..'input.db'
    local data=io.read(524317) or ''
    assert(#data>=28 and #data<=524316,'数据库文件大小有误')
    R.write(tmp,data)
    local ok,db=pcall(activate_database,tmp)
    os.remove(tmp)
    if not ok then error(db,0) end
    return {ok=true,db=db}
end
local function ifindex(dev)
    return tonumber(R.read('/sys/class/net/'..policy.device(dev)..'/ifindex') or '')
end
local function exists(dev)
    return ifindex(dev)~=nil
end
local function qdisc(dev)
    return R.capture('tc qdisc show dev '..policy.device(dev)) or ''
end
local function same_device(p,d)
    local saved=p.c['ifindex_'..d.key]
    -- Upgrade from a version that did not journal the device number.
    return not saved or saved==ifindex(d.dev)
end
local function ours(s,dev)
    if not s:find('qdisc htb '..policy.major..': root',1,true) then return false end
    -- A handle can be reused by a software-only QoS service. We only
    -- install hardware roots. Do not require a complete set of children
    -- here; a failed batch may have created just the root.
    local data=R.capture('tc -j qdisc show dev '..policy.device(dev))
    local rows=data and json.parse(data)
    assert(type(rows)=='table' and #rows>0,'无法确认 '..dev..' 的硬件根队列归属')
    for _,entry in ipairs(rows) do
        if entry.kind=='htb' and entry.handle==policy.major..':' and entry.root then
            return entry.offloaded==true
        end
    end
    return false
end
-- Check the offload flags and read back the exact class and weight
-- vector. Matching handles alone are not proof of an installed policy.
local function installed(d,weights)
    local dev=policy.device(d.dev)
    local q=json.parse(R.capture('tc -j qdisc show dev '..dev) or '[]')
    local parent=policy.major..':'..(d.channel==0 and 4 or d.channel)
    local root,child=false,false
    local expected=policy.percent(weights)
    for _,entry in ipairs(q or {}) do
        if entry.kind=='htb' and entry.handle==policy.major..':' and entry.root and entry.offloaded then
            root=true
        elseif entry.kind=='ets' and entry.handle=='a511:' and entry.parent==parent and entry.offloaded then
            local o=entry.options or {}
            if o.bands~=8 or type(o.quanta)~='table' or #o.quanta~=8 or type(o.priomap)~='table' then
                return false
            end
            for i=1,8 do
                if o.quanta[i]~=1514*expected[9-i] or o.priomap[i]~=i-1 then return false end
            end
            child=true
        end
    end
    if not root or not child then return false end
    local classes=json.parse(R.capture('tc -j class show dev '..dev) or '[]')
    for _,c in ipairs(classes or {}) do
        if c.class=='htb' and c.handle==parent and c.root and
           c.rate==d.rate*125 and c.ceil==d.rate*125 then return true end
    end
    return false
end
local function owns(p,dev)
    if p then
        for _,d in ipairs(p.dirs) do
            if d.dev==dev and same_device(p,d) then return true end
        end
    end
end
-- Debugfs counters cross a Lua 5.1 / json-c boundary. Never round them
-- through double or accept a value that the driver's u64 cannot emit.
R.u64=require('decimal').u64
-- A single read returns the three independent eight-queue banks.
-- Never fill in missing samples with zeros, which would look like a reset.
local function path_counters(raw,capable)
    local out={}
    local count=0
    for line in raw:gmatch('[^\n]+') do
        local k,q,b,h,p,v=line:match('^(%a+) ([0-7]) (%d+) (%d+) (%d+) (%d+)$')
        if k~='pon' and k~='ethernet' and k~='down' then return end
        if not (R.u64(b) and R.u64(h) and R.u64(p) and R.u64(v)) then return end
        local i=tonumber(q)+1
        local row=out[k] or {binds={}}
        if row.binds[i] then return end
        row.binds[i]=b
        if capable then
            row.hits=row.hits or {}
            row.packets=row.packets or {}
            row.bytes=row.bytes or {}
            row.hits[i],row.packets[i],row.bytes[i]=h,p,v
        end
        out[k]=row
        count=count+1
    end
    if count==24 then return out end
end
function R.npu()
    local val=R.read(R.param)
    local status=R.read(R.debug..'config') or ''
    local values={}
    for line in status:gmatch('[^\n]+') do
        local key,value=line:match('^([%w_]+):%s*(%d+)%s*$')
        if key then values[key]=value end
    end
    local n={patched=val~=nil,active=val and val:match('^[Y1]%s*$')~=nil or false,
        hit_capable=values.sqm_hit_capable=='1',v21=values.an_sqm_v21=='1',
        v31=values.an_sqm_v31=='1',l7=values.an_sqm_l7=='1',binds={},hits={},
        attached=values.npu_attached=='1',reported=values.an_sqm=='1',
        flowStats=values.flow_stats=='1',capacity=tonumber(values.foe_entries),
        uptime=tonumber((R.read('/proc/uptime') or ''):match('^[%d.]+') or '0')}
    n.hit_capable=n.hit_capable and n.flowStats and n.attached
    if n.v31 then n.paths=path_counters(R.read(R.debug..'an_sqm_counters') or '',n.hit_capable) end
    if n.v21 and n.flowStats and n.capacity==32768 then
        n.physical_slots=n.capacity
        n.capacity=n.capacity-2*4096
    end
    n.metrics_complete=true
    local function metric(key)
        local v=values['sqm_'..key]
        if not R.u64(v) then n.metrics_complete=false; return 0 end
        return tonumber(v)
    end
    local bytes,packets={},{}
    local complete=n.v31 and n.hit_capable and n.flowStats and n.attached
    for i=1,8 do
        n.binds[i]=metric('bind_q'..(i-1))
        n.hits[i]=metric('hit_q'..(i-1))
        -- Keep exact decimal strings across Lua 5.1 and the JSON boundary.
        bytes[i]=values['sqm_bytes_q'..(i-1)]
        packets[i]=values['sqm_packets_q'..(i-1)]
        if not R.u64(bytes[i]) or not R.u64(packets[i]) then complete=false end
    end
    if complete then n.bytes,n.packets=bytes,packets end
    for _,k in ipairs({'deferred','rejected','hw_accept','hw_error','hw_partial','slowpath',
                       'bind_fail','bind_unverified','bind_wdma','counter_rewind','pon_unmapped',
                       'bind_pon','bind_eth','bind_down','hit_pon','hit_eth','hit_down'}) do
        n[k]=metric(k)
    end
    return n
end
-- Suppress dynamic elements and counters but retain every hook, verdict,
-- interface and ownership comment. nft still prints a live element count.
local function table_state()
    local s=R.capture('nft -nst list table inet an_sqm')
    if s then return (s:gsub('[ \t]+# count %d+','')) end
    local list=assert(R.capture('nft list tables'),'无法读取 nft 表清单')
    assert(not ('\n'..list..'\n'):find('\ntable inet an_sqm\n',1,true),'无法确认 nft 表归属')
end
local function owned(s,p)
    if not s or not p then return false end
    if p.c.owner then return s:find('comment "an-sqm-'..p.c.owner..'"',1,true)~=nil end
    -- A still-active, pre-0.2.1 instance has no owner comment.
    return s:find('chain learn {',1,true) and s:find('chain up_q7 {',1,true) and
           s:find('chain down_q7 {',1,true) and s:find('queue num 7581',1,true)
end
local function check_table(p)
    local current=table_state()
    assert(not current or owned(current,p),'同名 nft 表已由其他服务接管，拒绝覆盖')
    return current
end
local function heartbeat(live)
    if type(live)~='table' then return false end
    if live.uptime~=nil then
        if type(live.uptime)~='number' then return false end
        local age=nix.sysinfo().uptime-live.uptime
        return age>=-1 and age<7
    end
    return type(live.time)=='number' and math.abs(os.time()-live.time)<6
end
-- procfs columns are queue, peer port ID, backlog, mode, range, queue
-- drops, netlink delivery drops, sequence and the compatibility field.
-- The counters have different lifetimes from our named nft counters.
function R.nfq(dns)
    local raw=R.read('/proc/net/netfilter/nfnetlink_queue')
    local out={available=raw~=nil,main={bound=false},dns={bound=false},dns_enabled=not not dns}
    if not raw then return out end
    for line in raw:gmatch('[^\n]+') do
        local number,id,waiting,drop,user=line:match(
            '^%s*(%d+)%s+(%d+)%s+(%d+)%s+%d+%s+%d+%s+(%d+)%s+(%d+)%s')
        if number=='7581' or number=='7582' then
            out[number=='7581' and 'main' or 'dns']={bound=true,id=tonumber(id),
                waiting=tonumber(waiting),dropped=tonumber(drop),user_dropped=tonumber(user)}
        end
    end
    return out
end
-- Called only by writers holding the controller lock. Collect before
-- replacing the table as well as on steady-state guard ticks. Never let
-- diagnostics block recovery. Recheck the exact owner and rules.
function R.observe_q4(p)
    if not (p.c.cycle and p.c.owner) then return end
    local rules=R.read(dir..'rules.snapshot')
    if not owned(rules,p) then return end
    local raw=R.capture('nft -j list counters table inet an_sqm')
    local obj=raw and json.parse(raw)
    local counts={}
    for _,entry in ipairs(obj and obj.nftables or {}) do
        local c=entry.counter
        if c and c.table=='an_sqm' and c.family=='inet'
          and (c.name=='bypass' or c.name=='parse_fallback') then
            if counts[c.name] then return end
            counts[c.name]=c.packets
        end
    end
    if not (counts.bypass and counts.parse_fallback) then return end
    local epoch=p.c.cycle..'/'..(R.read(dir..'counter-epoch') or '')
    local path=dir..'q4-events'
    local previous=R.transient(path)
    if previous and previous.epoch==epoch and previous.bypass==counts.bypass
      and previous.fallback==counts.parse_fallback then return end
    if rules~=table_state() then return end
    local live=R.transient(dir..'l7.json') or {}
    local event=require('history').q4_update(previous,epoch,p.c.start_binds and p.c.start_binds.kind,
        os.time(),counts.bypass,counts.parse_fallback,R.nfq(false),live.queue_id)
    if event then save(path,event) end
end
function R.healthy(p,nfq,snapshot)
    local ok,current=pcall(table_state)
    if not ok or not owned(current,p) or current~=R.read(dir..'rules.snapshot') then
        return false,'转发规则已更改或无法确认归属'
    end
    -- A live 0.2.1 table cannot account for the separate parser fallback.
    if not current:find('counter parse_fallback {',1,true) then return false end
    -- The old Ethernet port can remain up while netifd moves WAN to PON
    -- (or vice versa). Verify the logical binding even at commit and reset.
    if p.c.wan_selector and R.wan(p.c.wan_selector)~=p.wan then
        return false,'逻辑 WAN 已下线或切换到其他三层设备'
    end
    if not exists(p.lan) or not exists(p.wan) then return false,'LAN 或 WAN 设备已离线' end
    local n=snapshot and snapshot.npu or R.npu()
    if not (n.active and n.attached and n.v21 and n.v31 and n.l7 and n.reported) then
        return false,'未确认当前内核的 NPU 连接或 AN 智能 SQM 开关'
    end
    if snapshot then
        if snapshot.offload~='hardware' then return false,snapshot.offload_reason end
    else
        local ready,why=hardware(p,R.path(p))
        if not ready then return false,why end
    end
    for _,d in ipairs(p.dirs) do
        if d.dev and (not same_device(p,d) or not installed(d,p.weights)) then
            return false,d.dev..' 硬件整形速率、通道或八队列权重与已保存策略不一致'
        end
    end
    local live=snapshot and snapshot.l7 or R.transient(dir..'l7.json')
    local ack=R.transient(dir..'engine.ack')
    if not heartbeat(live) then return false,'七层分类器心跳中断，请检查 an-sqm-l7d' end
    if not (ack and ack.ok==true and type(live.token)=='string' and live.token==ack.token
        and peer_id(live.queue_id) and live.queue_id==ack.queue_id) then
        return false,'分类器尚未确认当前策略'
    end
    -- A heartbeat and an ack may both belong to a previous policy. Check
    -- the complete command against the independently stored live journal.
    if R.read(dir..'engine.applied')~=live.token or
       R.read(dir..'engine.cfg')~='run '..live.token..'\n'..engine_text(p) then
        return false,'七层引擎的指令或规则与当前策略不一致'
    end
    nfq=nfq or R.nfq(p.c.dns)
    if nfq.available then
        if nfq.main.id~=live.queue_id then return false,'分类队列 7581 未由当前分类器监听' end
        if p.c.dns and nfq.dns.id~=live.queue_id then return false,'DNS 队列 7582 未由当前分类器监听' end
    end
    -- After an interrupted DB replacement the on-disk file may be newer
    -- than the process, even when its last command was acknowledged.
    if p.c.db then
        local db,why
        if snapshot then db,why=snapshot.db,snapshot.db_error else db,why=R.inspect(true) end
        if why or (not db and live.db) then return false,why or '已加载的 oaf.db 文件不存在' end
        if db and (not live.db or live.db.crc32~=db.crc32 or live.db.bytes~=db.bytes or
                   live.db.version~=db.version or live.db.rules~=db.rules) then return false,'运行中的规则库与磁盘文件不一致' end
    elseif live.db then return false end
    return true
end
-- Never reset counters in a replaced or foreign table. Wait for the
-- classifier to publish the same reset request before reporting success.
function R.reset()
    local p=R.active()
    assert(p and R.healthy(p),'当前策略未正常运行，未清空计数')
    local id=uuid()
    local token=assert(R.read(dir..'engine.applied'),'缺少已确认的分类器版本')
    check_table(p)
    R.exec('nft reset counters table inet an_sqm')
    atomic(dir..'counter-epoch',id)
    os.remove(dir..'q4-events')
    atomic(dir..'reset',id)
    for _=1,40 do
        nix.nanosleep(0,50000000)
        local live=R.transient(dir..'l7.json')
        if live and live.token==token and live.reset_id==id then return {ok=true} end
    end
    os.remove(dir..'reset')
    error('已清空规则计数，但分类器未确认清零，请刷新后复核',0)
end
local function prepare(p,old)
    assert(exists(p.lan) and exists(p.wan),'LAN 或 WAN 设备不存在，请核对实际三层设备')
    local n=R.npu()
    assert(n.patched and n.l7 and n.v21 and n.v31,'缺少 AN7581 NPU 0.3.1 内核支持，请确认 950、951、952 补丁、NET_AIROHA_AN_SQM 和 debugfs')
    assert(n.attached,'NPU 尚未连接，请开启硬件分载并从 LAN 建立新外网连接后重试，检查固件和 debugfs')
    local path=R.path(p)
    assert(path.ready,path.reason)
    assert(hardware(p,path))
    p.c.path_key=path.key
    p.path=path
    assert(not n.active or old,'驱动开关已由其他服务启用')
    local current=check_table(old)
    p.c.owner=old and old.c.owner or uuid()
    for _,d in ipairs(p.dirs) do
        if d.dev then
            assert(exists(d.dev) and same_device(p,d),'整形设备缺失或已更换 '..d.dev)
            local q=qdisc(d.dev)
            local default=q:match('qdisc [%w_]+ 0: root')
            assert((default and not q:match('qdisc [%w_]+ [1-9a-f]%x*: parent')) or
                   (owns(old,d.dev) and ours(q,d.dev)),d.dev..' 已有自定义队列或无法读取，请先停用其他 QoS')
        end
    end
    R.write(dir..'check.cfg',engine_text(p))
    R.exec(daemon..' --verify '..dir..'check.cfg')
    -- Avoid even a trial hook registration for a verified, unchanged
    -- ruleset. Unregistering netfilter hooks can purge NFQUEUE packets.
    local nft=policy.nft(p)
    if not (old and current and current==R.read(dir..'rules.snapshot') and nft==policy.nft(old)) then
        R.write(dir..'check.nft',nft)
        R.exec('nft -c -f '..dir..'check.nft')
    end
end
local function detach(p,keep_active)
    if not p then return end
    local issues={}
    local function attempt(fn)
        local ok,msg=pcall(fn)
        if not ok then issues[#issues+1]=tostring(msg) end
    end
    for _,d in ipairs(p.dirs) do
        if d.dev and exists(d.dev) and same_device(p,d) then
            attempt(function()
                local current=qdisc(d.dev)
                assert(current~='','无法读取 '..d.dev..' 上的队列')
                if ours(current,d.dev) and same_device(p,d) then
                    R.exec('tc qdisc del dev '..d.dev..' root handle '..policy.major..':')
                end
            end)
        end
    end
    if not keep_active then
        attempt(function() if R.npu().active then R.write(R.param,'0\n') end end)
    end
    if #issues>0 then error(table.concat(issues,' / '),0) end
end
local function stop_all(p,other)
    local errors={}
    local function attempt(fn,...)
        local success,why=pcall(fn,...)
        if not success then errors[#errors+1]=tostring(why) end
    end
    -- No new flows should wait for classification during teardown.
    attempt(function()
        local current=table_state()
        if current and (owned(current,p) or owned(current,other)) then
            R.exec('nft delete table inet an_sqm')
        end
    end)
    attempt(engine,nil)
    attempt(detach,p)
    attempt(detach,other)
    if #errors>0 then error('停用尚未完成，保留恢复记录。'..table.concat(errors,' / '),0) end
    os.remove(dir..'rules.snapshot')
    os.remove(dir..'engine.applied')
    os.remove(dir..'engine.peer')
    os.remove(dir..'live')
end
local function install(p,previous)
    assert(p,'缺少待安装的策略')
    check_table(previous or p)
    do
        R.write(R.param,'1\n')
        local n=R.npu()
        assert(n.reported,'驱动未确认 AN7581 支持')
        p.c.start_binds=require('history').baseline(n,p.path.kind)
    end
    local batch=policy.tc(p)
    if batch~='' then
        R.write(dir..'setup.tc',batch)
        R.exec('tc -batch '..dir..'setup.tc')
        for _,d in ipairs(p.dirs) do
            if d.dev then assert(installed(d,p.weights),d.dev..' 未确认队列生效，请核对通道及硬件卸载支持') end
        end
    end
    -- Recreate our own table in a single nft transaction only after tc succeeds.
    engine(p)
    R.write(dir..'setup.nft',policy.nft(p))
    check_table(previous or p)
    R.exec('nft -f '..dir..'setup.nft')
    local current=check_table(p)
    assert(current,'nft 规则没有生效')
    atomic(dir..'rules.snapshot',current)
    -- The offload path may have changed while tc, NFQUEUE and nft were starting.
    local healthy,why=R.healthy(p)
    assert(healthy,why or '配置提交前复核失败，请检查 NPU、硬件分载、队列及七层数据库')
    p.c.cycle=uuid()
    save(dir..'live',p.c)
end
-- The service owns the existing hooks. A change of L7 policy or ETS
-- weights must not remove those hooks, reset live counters or reinstall
-- HTB. Topology, rates and DNS listener changes take the full path.
local function update_plan(p,old)
    if not (old and p and p.c.path_key==old.c.path_key and
            policy.nft(p)==policy.nft(old) and R.healthy(old)) then return end
    for i,d in ipairs(p.dirs) do
        local prev=old.dirs[i]
        if d.dev~=prev.dev or d.channel~=prev.channel or d.rate~=prev.rate then return end
    end
    return {weights=p.c.weights~=old.c.weights,engine=engine_text(p)~=engine_text(old)}
end
local function update_live(p,plan)
    if plan.weights then
        local batch=policy.retune(p)
        if batch~='' then
            R.write(dir..'weights.tc',batch)
            R.exec('tc -batch '..dir..'weights.tc')
        end
    end
    if plan.engine then engine(p) end
    local healthy,reason=R.healthy(p)
    assert(healthy,reason or '热更新未得到调度器或分类器确认')
    save(dir..'live',p.c)
end
function R.active()
    local live=R.object(dir..'live')
    if live then return policy.parse(live) end
end
local function resolve(c)
    local back={}
    for k,v in pairs(c) do back[k]=v end
    back.wan_selector=policy.logical(c.wan) and c.wan or nil
    back.wan=assert(R.wan(back.wan),'逻辑接口 '..tostring(c.wan)..' 未就绪，请检查三层设备')
    back.follow_up,back.follow_down=nil,nil
    local p=policy.parse(back)
    local path
    for _,d in ipairs(p.dirs) do
        if d.follow then
            path=path or R.path(p)
            local selected=assert(topology.select(path,d.key))
            -- Only persist concrete targets in the live journal. Teardown
            -- must find the previous qdisc even after netifd moves WAN.
            d.dev=policy.device(selected.master)
            d.channel=selected.channel
            back['port_'..d.key],back['channel_'..d.key]=d.dev,d.channel
            back['follow_'..d.key]=true
        end
        if d.dev then back['ifindex_'..d.key]=ifindex(d.dev) end
    end
    assert(not p.dirs[1].dev or p.dirs[1].dev~=p.dirs[2].dev,'两方向不能共用同一根队列')
    return p
end
-- Restoring a settings backup can change the policy without advancing
-- its revision. Compare saved choices, not the resolved device names.
function R.matches(c,p)
    if not c.enabled or (p.c.wan_selector or p.wan)~=c.wan then return false end
    for _,name in ipairs({'revision','mode','lan','uplink','up','down','weights',
                          'hosts','times','rules','db','dns','maps'}) do
        if c[name]~=p.c[name] then return false end
    end
    for _,d in ipairs(p.dirs) do
        if d.dev then
            local port=c['port_'..d.key]
            if d.follow then
                if port~='@auto' then return false end
            elseif port~=d.dev or tonumber(c['channel_'..d.key])~=d.channel then
                return false
            end
        end
    end
    return true
end
function R.guard()
    local p=R.active()
    if p then
        local checked,healthy,why=pcall(R.healthy,p)
        if not checked then
            why='无法核对运行状态 '..tostring(healthy)
            healthy=false
        end
        if healthy then
            local cfg=R.config()
            if R.matches(cfg,p) and R.wan(cfg.wan)==p.wan then
                pcall(R.observe_q4,p)
                return {ok=true}
            end
            return R.change('reconcile')
        end
        -- Even a broken saved configuration must not prevent cleanup
        -- when the current WAN, NPU or classifier disappears.
        R.change('stop')
        local cfg=R.config()
        local wan=cfg.enabled and R.wan(cfg.wan)
        local current=wan==p.wan and R.path(p)
        -- A new logical device is resolved afresh. Do not immediately
        -- re-install on the old device after its carrier disappeared.
        if wan and (not current or (current.ready and current.key~=p.c.path_key)) then
            return R.change('reconcile')
        end
        R.write(dir..'error',(why or '硬件分载或七层引擎异常')..'。监视程序会重试，未启用软件整形。')
        return {ok=false}
    end
    if R.config().enabled then return R.change('reconcile') end
    return {ok=true}
end
function R.change(command,request)
    local old=R.active()
    local saved=command=='stop' and {enabled=false,revision=0} or R.config()
    assert(saved,'缺少 '..R.cfg)
    local c=saved
    if command=='apply' or command=='check' then
        assert(type(request)=='table' and request.revision==saved.revision,'页面已过期，请重新载入后操作')
        c={}
        -- Keep CLI requests generated by 0.2.x working in automatic mode.
        if request.uplink==nil and saved.uplink=='auto' then request.uplink='auto' end
        for k in pairs(saved) do
            assert(type(request[k])==type(saved[k]),'缺少或无效的配置项 '..k)
            c[k]=request[k]
        end
        c.revision=saved.revision+1
    end
    local p
    if command~='stop' and (c.enabled or command=='check') then
        assert(command=='check' or not R.read(dir..'service-paused'),'服务已停止，请先启动 an-sqm')
        p=resolve(c)
        if (command=='reconcile' or command=='start') and old and old.wan==p.wan
          and R.matches(c,old) and R.healthy(old) then
            os.remove(dir..'error')
            return {ok=true}
        end
        prepare(p,old)
    elseif command=='apply' then
        policy.parse(c)
    end
    if command=='check' then
        return {ok=true,rules=#p.rules,domains=#p.domains,wan=p.wan,path=p.path,dirs=p.dirs}
    end
    local hot=command=='apply' and update_plan(p,old)
    if old and not hot then pcall(R.observe_q4,old) end
    if old or p or command=='apply' then
        if command=='apply' then save(R.cfg..'.pending',c) end
        if old or p then
            save(dir..'pending',{before=old and old.c,after=p and p.c})
        end
        local success,why=pcall(function()
            if hot then
                p.c.cycle=old.c.cycle
                p.c.start_binds=old.c.start_binds
                update_live(p,hot)
            else
                if p then
                    detach(old,true)
                    install(p,old)
                elseif old then stop_all(old) end
            end
            if command=='apply' then assert(os.rename(R.cfg..'.pending',R.cfg)) end
        end)
        if not success then
            os.remove(R.cfg..'.pending')
            local restored,err=pcall(function()
                if hot then update_live(old,hot); return end
                if not old and not p then return end
                if command=='stop' then error('停用失败，等待重试',0) end
                stop_all(p,old)
                if old then
                    old.c.owner=old.c.owner or uuid()
                    prepare(old,nil)
                    install(old)
                end
            end)
            if restored then os.remove(dir..'pending') end
            error(tostring(why)..(restored and '。已回退到原策略' or '。回退失败 '..tostring(err)),0)
        end
        os.remove(dir..'pending')
    end
    os.remove(dir..'error')
    return {ok=true,revision=c.revision,retuned=hot and hot.weights or false,
            reclassified=hot and hot.engine or false,preserved=not not hot}
end
-- An interrupted transaction leaves a journal in tmpfs. Only touch recorded handles.
function R.recover(action)
    local j=R.object(dir..'pending')
    if j then
        stop_all(j.after and policy.parse(j.after),j.before and policy.parse(j.before))
        os.remove(dir..'pending')
    end
    -- DB repair is independent of releasing queues and the offload gate.
    -- Imports perform recovery after validating the complete candidate.
    if action=='stop' or action=='import' or action=='upload' or action=='uploadcfg' then return end
    local ok,why=pcall(recover_db)
    if not ok then
        if action=='guard' then
            local live=R.active()
            if live and live.c.db then R.change('stop') end
            if not R.config().db then return end
        end
        error(why,0)
    end
end
return R
