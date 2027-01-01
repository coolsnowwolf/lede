-- SPDX-License-Identifier: GPL-2.0-only
-- Pure policy compiler. Do not use user text directly in nft, tc or shell commands.
local M = { dscp = {46,40,32,24,0,16,10,8}, major = 'a510' }
local fmt = string.format
local function check(ok, why)
    if not ok then error(why, 0) end
    return ok
end
local function uint(v, lo, hi, field)
    local n = tonumber(v)
    check(n and n >= lo and n <= hi and n == math.floor(n),
          field .. ' 需为 ' .. lo .. ' 至 ' .. hi .. ' 的整数')
    return n
end
function M.device(s)
    check(type(s)=='string' and #s<=15 and s:match('^[%w_][%w_%.%-]*$') and s~='lo',
          '无效的网络设备名')
    return s
end
function M.logical(s)
    if s=='auto' then return 'wan' end
    if type(s)=='string' and s:sub(1,1)=='@' then
        check(#s<=33 and s:match('^@[%w_][%w_%-]*$'),'无效的逻辑 WAN 接口名')
        return s:sub(2)
    end
end
local function addr(s, where)
    local parts={}
    if s:find(':') then
        check(not s:find('[^%x:]') and #s<=39 and not s:find(':::') and
            not s:match('^:[^:]') and not s:match('[^:]:$'), where)
        local _, gaps = s:gsub('::','')
        local n=0
        for a in s:gmatch('[^:]+') do n=n+1; check(#a<=4,where) end
        check((gaps==1 and n<8) or (gaps==0 and n==8),where)
        if gaps==1 then
            local a,b=s:match('^(.-)::(.-)$')
            s=(#a>0 and a..':' or '')..string.rep('0:',8-n)..b
        end
        for a in s:gmatch('[^:]+') do parts[#parts+1]=fmt('%x',tonumber(a,16)) end
        return table.concat(parts,':'), 'ip6'
    end
    check(s:match('^%d+%.%d+%.%d+%.%d+$'),where)
    for a in s:gmatch('%d+') do
        check(#a<=3 and (a=='0' or a:sub(1,1)~='0') and tonumber(a)<=255,where)
    end
    return s, 'ip'
end
function M.address(s)
    check(type(s)=='string' and #s<=39,'无效的 IP 地址')
    return addr(s,'无效的 IP 地址')
end
-- Return a canonical literal/prefix. Refuse host bits in a network
-- selector so an accidental "/24" cannot silently widen a host rule.
local function network(s,loc)
    if s:match('^%x%x:%x%x:%x%x:%x%x:%x%x:%x%x$') then
        check(tonumber(s:sub(1,2),16)%2==0 and s~='00:00:00:00:00:00',loc..'，请填写单播 MAC 地址')
        return s:lower()
    end
    local a,b=s:match('^([^/]+)/(%d+)$')
    local ip,family=addr(a or s,loc)
    local v6=family=='ip6'
    if v6 then check(not ip:match('^0:0:0:0:0:ffff:'),loc..'，请使用原生 IPv4 地址') end
    if not b then return ip end
    local size=v6 and 128 or 32
    local bits=uint(b,0,size,loc)
    check(#b<=3 and tostring(bits)==b,loc)
    if bits==size then return ip end
    local width=v6 and 16 or 8
    local left=bits
    for part in ip:gmatch(v6 and '[^:]+' or '[^.]+') do
        local x=tonumber(part,v6 and 16 or 10)
        check(x%2^math.max(0,width-left)==0,loc..'，请填写网段首地址')
        left=math.max(0,left-width)
    end
    return ip..'/'..bits
end
local function qualifiers(rest,loc,r,allow_source)
    for token in rest:gmatch('%S+') do
        local key,val=token:match('^([a-z]+)=(%S+)$')
        check(key and not r[key],loc..'，参数重复或格式不符')
        if key=='days' then
            check(#val<=7 and val:match('^[1-7]+$'),loc..'，星期用 1 至 7 表示')
            local days={}
            for d in val:gmatch('.') do
                check(not days[d],loc..'，星期重复')
                days[d]=true
            end
            r.days=val
        elseif key=='src' and allow_source then
            r.src=val=='*' and '*' or network(val,loc)
        elseif key=='evidence' and allow_source then
            check(val=='direct' or val=='dns' or val=='port',loc..'，证据可选 direct、dns 或 port')
            r.evidence=val
        else
            error(loc..'，未知条件 '..key,0)
        end
    end
end
local function lines(s,field,max,fn)
    check(type(s)=='string' and #s<=196608 and not s:find('%z'), field..' 文本无效或过长')
    local result,lineno={},0
    for row in (s..'\n'):gmatch('(.-)\n') do
        lineno=lineno+1
        check(#row<=641,field..' 第 '..lineno..' 行过长')
        local r=row:match('^%s*(.-)%s*$')
        if #r>0 and r:sub(1,1)~='#' then
            local loc=field..' 第 '..lineno..' 行有误'
            check(#r<=640 and #result<max,loc..'，最多 '..max..' 条，每行不超过 640 字节')
            result[#result+1]=fn(r,loc)
        end
    end
    return result
end
local function domain(s,loc)
    s=s:lower()
    check(#s<=253 and s:match('^[%w%-%.]+$') and s:find('%.') and not s:find('%.%.')
        and not s:match('^%.') and not s:match('%.$') and s:match('[a-z]'),loc)
    for label in s:gmatch('[^.]+') do
        check(#label<=63 and not label:match('^%-') and not label:match('%-$'),loc)
    end
    return s
end
local function ports(s,loc)
    local t={}
    for item in (s..','):gmatch('(.-),') do
        local l,h=item:match('^(%d+)%-(%d+)$')
        if not l then l=item:match('^%d+$'); h=l end
        check(l and #l<=5 and #h<=5 and #t<16,loc)
        t[#t+1]={uint(l,1,65535,loc),uint(h,tonumber(l),65535,loc)}
    end
    table.sort(t,function(a,b) return a[1]<b[1] end)
    local list,prev={},0
    for _,v in ipairs(t) do
        check(v[1]>prev,loc..'，端口范围重复')
        list[#list+1]=v[1]..(v[2]>v[1] and '-'..v[2] or '')
        prev=v[2]
    end
    return table.concat(list,',')
end
local function clock(s,loc)
    local h,m=s:match('^(%d%d):(%d%d)$')
    check(h and tonumber(h)<24 and tonumber(m)<60,loc)
    return tonumber(h)*60+tonumber(m)
end
function M.parse(c)
    check(type(c)=='table' and type(c.enabled)=='boolean','配置格式无效')
    check(c.mode=='ppe' and type(c.dns)=='boolean' and type(c.db)=='boolean','仅支持 NPU 硬件模式，请升级配置')
    check(c.uplink==nil or c.uplink=='auto' or c.uplink=='pon' or c.uplink=='ethernet','无效的 WAN 接入方式')
    local p={ c=c, lan=M.device(c.lan),wan=M.logical(c.wan) and c.wan or M.device(c.wan),
              weights={}, domains={}, dirs={}, hosts={}, times={} }
    check(c.wan~=c.lan,'LAN 与 WAN 设备不能相同')
    check(type(c.weights)=='string' and #c.weights<64, '请填写八个权重')
    for w in c.weights:gmatch('%S+') do
        p.weights[#p.weights+1]=uint(w,1,100,'队列权重')
    end
    check(#p.weights==8,'请填写八个权重')
    for _,key in ipairs({'up','down'}) do
        local d={key=key,rate=uint(c[key],0,10000000,key)}
        if d.rate>0 then
            local port=c['port_'..key]
            d.follow=(port=='@auto' or c['follow_'..key]==true)
            if port~='@auto' then
                d.dev=M.device(port)
                d.channel=uint(c['channel_'..key],0,3,'QDMA 通道')
            end
            check(d.rate>=256 and d.rate%8==0, '硬件整形速率至少 256 kbit/s，且须为 8 的倍数')
        end
        p.dirs[#p.dirs+1]=d
    end
    check(not p.dirs[1].dev or p.dirs[1].dev~=p.dirs[2].dev,'两方向不能共用同一根队列')
    local names={}
    p.rules=lines(c.rules,'应用规则',2048,function(s,loc)
        local q,proto,port,host,name=s:match('^[Qq]([0-7])%s+(%a+)%s+(%S+)%s+(%S+)%s+(.+)$')
        check(q and (proto=='tcp' or proto=='udp' or proto=='any') and
            (port~='-' or host~='-') and #name<=80 and not name:find('%c'),loc)
        local r={q=tonumber(q),proto=proto,name=name}
        if port~='-' then r.ports=ports(port,loc) end
        if host~='-' then
            host=domain(host,loc)
            if not names[host] then
                p.domains[#p.domains+1]=host
                names[host]=#p.domains
            end
            r.set=names[host]
        end
        return r
    end)
    local seen={}
    p.hosts=lines(c.hosts,'终端策略',128,function(s,loc)
        local a,q,n=s:match('^(%S+)%s+Q([0-7])%s+(.+)$')
        check(a and #n<=80 and not n:find('%c'),loc)
        local ip=network(a,loc)
        check(not seen[ip],loc..'，地址重复')
        seen[ip]=true
        return {ip=ip,q=tonumber(q),name=n}
    end)
    local function window(b,e,loc)
        local a,z=clock(b,loc),clock(e,loc)
        check(a~=z,loc..'，起止时刻不能相同')
        return a,z
    end
    p.times=lines(c.times,'时段策略',128,function(s,loc)
        local a,b,e,q,rest=s:match('^(%S+)%s+(%S+)%s+(%S+)%s+Q([0-7])(.*)$')
        check(a and (rest=='' or rest:match('^%s')),loc)
        local r={ip=a=='*' and '*' or network(a,loc),q=tonumber(q)}
        r.start,r.finish=window(b,e,loc)
        qualifiers(rest,loc,r,false)
        return r
    end)
    local protocols={unknown=1,tls=1,http=1,dns=1,quic=1,stun=1,ssh=1,bittorrent=1,sip=1,http2=1,mqtt=1,rtsp=1,ntp=1,rdp=1,
                     dtls=1,turn=1,websocket=1,smb=1,rtcp=1,rtp=1,btdht=1,bttracker=1}
    p.maps=lines(c.maps,'应用映射',256,function(s,loc)
        local k,v,q,rest=s:match('^(%a+)%s+(%S+)%s+Q([0-7])(.*)$')
        check(k and (rest=='' or rest:match('^%s')),loc)
        local r={kind=k,val=v,q=tonumber(q),start=0,finish=0}
        if k=='app' then check(v:match('^%d+$'),loc); r.val=uint(v,1,65535,loc)
        elseif k=='category' then check(v:match('^%d+$'),loc); r.val=uint(v,0,12,loc)
        elseif k=='proto' then check(protocols[v],loc)
        else check(k=='alpn' and #v<=63 and v:match('^[%w%._%+%/%-]+$'),loc) end
        if rest:match('^%s+%d') then
            local b,e,opts=rest:match('^%s+(%S+)%s+(%S+)(.*)$')
            check(b,loc)
            r.start,r.finish=window(b,e,loc)
            rest=opts
        end
        qualifiers(rest,loc,r,true)
        return r
    end)
    return p
end

-- Only this normalized, validated representation reaches the daemon.
function M.engine(p,hasdb)
    local t={p.c.db and hasdb and 'db 1' or 'db 0',p.c.dns and 'dns 1' or 'dns 0'}
    for _,r in ipairs(p.rules) do
        t[#t+1]=fmt('rule %d %s %s %s %s',r.q,r.proto,r.ports or '-',p.domains[r.set] or '-',r.name)
    end
    local function suffix(m)
        return (m.src and ' src='..m.src or '')..(m.days and ' days='..m.days or '')..
               (m.evidence and ' evidence='..m.evidence or '')
    end
    for _,list in ipairs({p.times,p.hosts}) do
        for _,h in ipairs(list) do
            t[#t+1]=fmt('host %s %d %d %d',h.ip,h.q,h.start or 0,h.finish or 0)..suffix(h)
        end
    end
    for _,m in ipairs(p.maps) do
        t[#t+1]=fmt('map %s %s %d %d %d',m.kind,m.val,m.q,m.start,m.finish)..suffix(m)
    end
    return table.concat(t,'\n')..'\n'
end

-- sch_ets converts quanta into integer percentages. Keep every band nonzero.
function M.percent(weights)
    local sum,acc,used,result=0,0,0,{}
    for _,w in ipairs(weights) do sum=sum+w end
    if sum==100 then return weights end
    for j,w in ipairs(weights) do
        acc=acc+w
        local next_used=math.floor(acc*92/sum)
        result[j]=1+next_used-used
        used=next_used
    end
    return result
end
local function hard(p,d,emit)
    local id=d.channel==0 and 4 or d.channel
    local q={}
    local shares=M.percent(p.weights)
    for j=8,1,-1 do q[#q+1]=1514*shares[j] end
    emit('qdisc add dev %s root handle %s: htb offload',d.dev,M.major)
    emit('class add dev %s parent %s: classid %s:%d htb rate %dkbit ceil %dkbit quantum 32768',
         d.dev,M.major,M.major,id,d.rate,d.rate)
    emit('qdisc add dev %s parent %s:%d handle a511: ets bands 8 quanta %s priomap 0 1 2 3 4 5 6 7',
         d.dev,M.major,id,table.concat(q,' '))
end
function M.tc(p)
    local t={}
    local function emit(...) t[#t+1]=fmt(...) end
    for _,d in ipairs(p.dirs) do
        check(d.rate==0 or d.dev,'整形通道尚未解析')
        if d.dev then
            hard(p,d,emit)
        end
    end
    return #t==0 and '' or table.concat(t,'\n')..'\n'
end
-- Weight-only changes must not tear down the live flow classifier.
function M.retune(p)
    local cmds={}
    for line in M.tc(p):gmatch('[^\n]+') do
        if line:match('^qdisc add .* handle a511: ets ') then
            cmds[#cmds+1]=line:gsub(' add ',' change ',1)
        end
    end
    return #cmds>0 and table.concat(cmds,'\n')..'\n' or ''
end

-- NF_ACCEPT reinjects at the NEXT hook. Never put the commit rules in the
-- queue chain. The high byte 0xa8..0xaf is reserved, the low 24 bits survive.
function M.nft(p)
    local t={}
    local function emit(...) t[#t+1]=fmt(...) end
    emit('add table inet an_sqm')
    emit('delete table inet an_sqm')
    emit('table inet an_sqm {')
    if p.c.owner then
        check(type(p.c.owner)=='string' and p.c.owner:match('^[%x%-]+$') and #p.c.owner==36,'无效的运行标识')
        emit(' comment "an-sqm-%s"',p.c.owner)
    end
    emit(' counter bypass {}')
    emit(' counter parse_fallback {}')
    emit(' chain learn {')
    emit('  type filter hook forward priority -146; policy accept;')
    emit('  iifname "%s" oifname "%s" meta l4proto { tcp, udp } ct direction original ct mark & 0xff000000 == 0 meta priority set "a758:fe" queue num 7581 bypass',p.lan,p.wan)
    -- Only an undecided UDP conversation needs reply evidence. The
    -- classifier receives the direction in NFQA_PRIORITY after NAT.
    emit('  iifname "%s" oifname "%s" meta l4proto udp ct direction reply ct mark & 0xff000000 == 0 meta priority set "a758:fc" queue num 7581 bypass',p.wan,p.lan)
    emit(' }')
    if p.c.dns then
        emit(' chain resolver {')
        emit('  type filter hook output priority -146; policy accept;')
        emit('  oifname "%s" udp sport 53 queue num 7582 bypass',p.lan)
        emit(' }')
    end
    for _,key in ipairs({'up','down'}) do
        local up=key=='up'
        for _,v in ipairs({4,6}) do
            emit(' set %s%d { type ipv%d_addr; flags dynamic,timeout; timeout 24h; size 512; counter; }',key,v,v)
        end
        for q=0,7 do
            emit(' counter %sq%d {}',key,q)
            emit(' chain %s_q%d {',key,q)
            emit('  counter name "%sq%d"',key,q)
            emit('  ip dscp set %d',M.dscp[q+1])
            emit('  ip6 dscp set %d',M.dscp[q+1])
            emit('  meta priority set "a758:%x"',7-q)
            emit(' }')
        end
        emit(' chain %s {',key)
        for _,v in ipairs({4,6}) do
            emit('  meta nfproto ipv%d update @%s%d { %s %s counter }',v,key,v,v==4 and 'ip' or 'ip6',up and 'saddr' or 'daddr')
        end
        for q=0,7 do
            emit('  ct mark & 0xff000000 == 0x%02x000000 goto %s_q%d',168+q,key,q)
        end
        emit('  ct mark & 0xff000000 != 0 return')
        if not up then emit('  meta l4proto tcp meta priority set "a758:ff" return') end
        emit('  meta priority "a758:ff" return')
        for q=0,7 do
            emit('  meta priority "a758:%x" ct mark set ct mark & 0x00ffffff | 0x%02x000000 goto %s_q%d',128+q,168+q,key,q)
        end
        emit('  meta priority "a758:fd" counter name "parse_fallback" ct mark set ct mark & 0x00ffffff | 0xac000000 goto %s_q4',key)
        emit('  meta priority "a758:%s" counter name "bypass" ct mark set ct mark & 0x00ffffff | 0xac000000 goto %s_q4',up and 'fe' or 'fc',key)
        if not up then emit('  meta priority set "a758:ff"') end
        emit(' }')
    end
    emit(' chain route {')
    emit('  type filter hook forward priority -145; policy accept;')
    emit('  iifname "%s" oifname "%s" meta l4proto { tcp, udp } ct direction original jump up',p.lan,p.wan)
    emit('  iifname "%s" oifname "%s" meta l4proto { tcp, udp } ct direction reply jump down',p.wan,p.lan)
    emit(' }')
    emit(' chain cleanup {')
    emit('  type filter hook forward priority 145; policy accept;')
    emit('  iifname "%s" oifname "%s" meta priority { "a758:80"-"a758:87", "a758:fc"-"a758:ff" } meta priority set "0:3"',p.lan,p.wan)
    emit('  iifname "%s" oifname "%s" meta priority { "a758:80"-"a758:87", "a758:fc"-"a758:ff" } meta priority set "0:3"',p.wan,p.lan)
    emit(' }')
    emit('}')
    return table.concat(t,'\n')..'\n'
end
return M
