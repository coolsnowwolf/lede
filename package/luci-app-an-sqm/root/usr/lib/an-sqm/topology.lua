-- SPDX-License-Identifier: GPL-2.0-only
-- Match the L3 devices used by nft with real PPE egress devices. A name
-- such as "pon0" is not evidence of a PON bearer. Only the driver knows
-- whether a VLAN resolves to a unique GEM/T-CONT or a fixed EPON LLID.
local json=require 'luci.jsonc'
local policy=require 'policy'
local T={}
local function failure(reason,path)
    path=path or {}
    path.ready=false
    path.reason=reason
    return path
end
local function bounded(x,a,b)
    local n=tonumber(x)
    if n and n>=a and n<=b and n==math.floor(n) then return n end
end
local function parse_ports(s)
    local ports={}
    for line in s:gmatch('[^\n]+') do
        local d={}
        for k,v in line:gmatch('([%w_]+)=([^%s]+)') do d[k]=v end
        local i=bounded(d.ifindex,1,2147483647)
        local ch=bounded(d.channel,-1,31)
        if not (i and ch) then return end
        local gem=bounded(d.gem,0,65535)
        if d.vid then
            local port=ports[i]
            local vid=bounded(d.vid,0,4094) or (d.vid=='65535' and 65535)
            if not (vid and gem and port and port.kind=='pon') or port.tags[vid] then return end
            port.tags[vid]={channel=ch,gem=gem}
        else
            local lower=bounded(d.lower,1,2147483647)
            local dsa=bounded(d.dsa,-1,31)
            local gdm=bounded(d.gdm,1,4)
            local qdma=bounded(d.qdma,0,1)
            if ports[i] or not (lower and dsa and gdm and qdma and bounded(d.htb,0,1)) then return end
            if d.kind=='pon' then
                if not gem or not (d.bearer=='gpon' or d.bearer=='epon') or gdm~=2 or dsa>=0 then return end
            elseif d.kind~='ethernet' or ch<0 or ch>3 then return end
            ports[i]={kind=d.kind,idx=i,lower=lower,dsa=dsa,gdm=gdm,channel=ch,qdma=qdma,
                      htb=d.htb=='1',bearer=d.bearer,gem=gem,tags={}}
        end
    end
    return ports
end
-- netifd can briefly retain a healthy status after carrier loss. A
-- manual L3 device does not have a netifd status at all. Check every
-- WAN layer, including the PPP lower device and DSA conduit. A working
-- tunnel may report UNKNOWN operstate together with IFF_UP.
local function wan_up(link)
    if not link then return false end
    local state=link.operstate
    if state=='DOWN' or state=='LOWERLAYERDOWN' or state=='NOTPRESENT' or
        state=='DORMANT' or state=='TESTING' then return false end
    local up=false
    for _,flag in ipairs(link.flags or {}) do
        if flag=='NO-CARRIER' then return false end
        if flag=='UP' then up=true end
    end
    return up
end
-- iproute2 supplies the VLAN ID even for renamed interfaces. netifd
-- supplies the lower device of a PPPoE L3 interface.
local function resolve(R,p)
    local ports=parse_ports(R.read(R.debug..'an_sqm_ports') or '')
    if not ports or not next(ports) then return failure('无法确认驱动端口，请核对 AN7581 内核补丁与 debugfs') end
    local links=json.parse(R.capture('ip -j -d link show') or '[]')
    local byname,byidx,bridges={},{},{}
    for _,it in ipairs(links or {}) do
        if pcall(policy.device,it.ifname) and type(it.ifindex)=='number' then
            byname[it.ifname],byidx[it.ifindex]=it,it.ifname
            if it.master then
                local list=bridges[it.master] or {}
                list[#list+1]=it.ifname
                bridges[it.master]=list
            end
        end
    end
    if not byname[p.wan] or not byname[p.lan] then
        return failure('请检查 LAN、WAN 三层设备与 ip-full')
    end
    local dump
    local function base(dev)
        if not dump then dump=json.parse(R.capture('ubus -t 2 call network.interface dump') or '{}') or {} end
        local found
        for _,v in ipairs(dump.interface or {}) do
            if v.l3_device==dev and v.proto=='pppoe' and v.device and v.device~=dev
                and v.up~=false and v.pending~=true and v.available~=false then
                if found and found~=v.device then return end
                found=v.device
            end
        end
        return found
    end
    local function walk(name,tags,poe,depth,wan,rows)
        local it=byname[name]
        if not it or depth>8 then return '无法解析物理链路，请检查接口层级' end
        if wan and not wan_up(it) then return 'WAN 设备 '..name..' 已停用或链路未就绪' end
        local d=ports[it.ifindex]
        if d then
            local vid=tags[#tags]
            local b=d
            if vid and d.kind=='pon' then b=d.tags[vid] or d.tags[65535] or {} end
            local master=byidx[d.lower]
            if not master then return '无法确认 GDM 物理设备' end
            if wan and not wan_up(byname[master]) then return 'WAN 物理设备 '..master..' 已停用或链路未就绪' end
            local row={dev=name,idx=d.idx,master=master,master_idx=d.lower,kind=d.kind,gdm=d.gdm,
                       dsa=d.dsa>=0 and d.dsa or nil,vid=vid,inner=tags[2] and tags[1] or nil,
                       bearer=d.bearer,gem=d.bearer=='gpon' and b.gem or nil,pppoe=poe,
                       qdma=d.qdma,channel=b.channel or -1,htb=d.htb}
            row.shape=d.htb and row.channel>=0 and row.channel<=3
            rows[#rows+1]=row
            return
        end
        local info=it.linkinfo or {}
        if info.info_kind=='vlan' then
            local data=info.info_data or {}
            local vid=bounded(data.id,0,4094)
            if not vid or data.protocol~='802.1Q' then return '仅支持已确认的 802.1Q VLAN' end
            if #tags+(poe and 1 or 0)>=2 then return 'flowtable 最多承载两层封装，PPPoE 占一层' end
            local t={unpack(tags)}
            t[#t+1]=vid
            return walk(it.link or byidx[it.link_index],t,poe,depth+1,wan,rows)
        elseif info.info_kind=='bridge' then
            local ports_in_bridge=bridges[name] or {}
            local filtering=(info.info_data or {}).vlan_filtering
            if wan and (#ports_in_bridge~=1 or filtering==true or tonumber(filtering)==1) then
                return 'WAN 网桥有多个出口或启用桥 VLAN 过滤，无法唯一确定业务承载'
            end
            for _,member in ipairs(ports_in_bridge) do
                local why=walk(member,tags,poe,depth+1,wan,rows)
                if wan and why then return why end
            end
            return
        end
        if wan and not poe and #tags==0 then
            local lower=base(name)
            if lower then return walk(lower,{},true,depth+1,true,rows) end
        end
        return '未找到 '..name..' 对应的 AN7581 硬件出口，请检查 PPPoE 底层设备或驱动'
    end
    local up,down={},{}
    local err=walk(p.wan,{},false,0,true,up)
    if err or #up~=1 then return failure(err or '无法唯一确定 WAN 硬件出口') end
    local path=up[1]
    path.wan=p.wan
    path.lan=p.lan
    path.l3_index=byname[p.wan].ifindex
    path.lan_index=byname[p.lan].ifindex
    if p.c.uplink and p.c.uplink~='auto' and path.kind~=p.c.uplink then
        return failure('实际 WAN 是'..(path.kind=='pon' and '光口' or '网口')..'，与锁定的接入方式不符',path)
    end
    if path.channel<0 then
        return failure('PON '..(path.vid and ('VLAN '..path.vid) or '无标签业务')..
            ' 尚无唯一的 GEM / T-CONT 或 LLID，可能未上线或存在 P-bit 分流',path)
    end
    err=walk(p.lan,{},false,0,false,down)
    if err or #down==0 then return failure(err or 'LAN 没有可确认的硬件出口',path) end
    path.outputs={}
    for _,d in ipairs(down) do
        if d.kind=='ethernet' then path.outputs[#path.outputs+1]=d end
    end
    if #path.outputs==0 then return failure('没有可确认的 LAN 网口',path) end
    table.sort(path.outputs,function(a,b) return a.idx<b.idx end)
    local key={}
    for _,k in ipairs({'l3_index','lan_index','idx','master_idx','kind','gdm','dsa','qdma','channel',
                       'bearer','gem','vid','inner','pppoe'}) do key[#key+1]=tostring(path[k]) end
    path.key=table.concat(key,'/')
    path.ready=true
    return path
end
function T.describe(R,p)
    local ok,path=pcall(resolve,R,p)
    if ok then return path end
    return failure('读取硬件拓扑失败，请检查 ip-full、netifd 和驱动端口表')
end

-- nft_flowtable_find_dev checks the actual ingress device, including
-- the DSA user port. An unrelated hardware table cannot satisfy this.
function T.coverage(path,devices)
    if not path.ready then return false,path.reason end
    if not devices[path.dev] then return false,'fw4 硬件流表未覆盖 WAN 物理设备 '..path.dev end
    local covered=0
    for _,d in ipairs(path.outputs) do
        d.covered=devices[d.dev] or false
        if d.covered then covered=covered+1 end
    end
    if covered==0 then return false,'fw4 硬件流表未覆盖 '..path.lan..' 的物理网口' end
    path.covered=covered
    return true
end

-- Automatic shaping is opt-in. Never pick the first member of a
-- multi-channel bridge, even if one member is absent from fw4.
function T.select(path,key)
    if not path.ready then return nil,path.reason end
    local chosen
    if key=='up' then chosen=path
    else
        for _,d in ipairs(path.outputs) do
            if chosen and (chosen.master~=d.master or chosen.channel~=d.channel or chosen.qdma~=d.qdma) then
                return nil,'LAN 有多个硬件出口通道，请手动指定下行 GDM 设备和通道'
            end
            chosen=d
        end
    end
    if not chosen or not chosen.shape then
        return nil,'自动选择的'..(key=='up' and '上行' or '下行')..'通道不支持 HTB / ETS，速率设为 0 可保留 NPU 七层选队'
    end
    return chosen
end

-- Only/always shape the exact physical channel approved by the driver.
-- E.g., a PON T-CONT 12 is not equivalent to QDMA channel 0.
function T.verify(p,path)
    if not path.ready then return false,path.reason end
    if p.c.path_key and path.key~=p.c.path_key then return false,'WAN 承载、设备或通道已改变' end
    for _,d in ipairs(p.dirs or {}) do
        if d.follow then
            local chosen,why=T.select(path,d.key)
            if not chosen then return false,why end
            if chosen.master~=d.dev or chosen.channel~=d.channel then
                return false,'自动整形出口或通道已发生变化'
            end
        end
        if d.dev then
            local found
            if d.key=='up' then found=path
            else
                for _,e in ipairs(path.outputs) do
                    if e.master==d.dev and e.channel==d.channel and e.covered then found=e;break end
                end
            end
            if not found then return false,'下行整形设备和通道未匹配已分载的 LAN 出口' end
            if not found.shape then
                return false,'此通道不支持安全安装 HTB / ETS，速率设为 0 可保留 NPU 七层选队'
            end
            if found.master~=d.dev or found.channel~=d.channel then
                return false,'上行整形应使用 '..found.master..' 的通道 '..found.channel
            end
            if d.key=='down' and found.qdma==path.qdma and found.channel==path.channel then
                return false,'上行和下行共享同一个 QDMA 通道，不能单独限速'
            end
            if d.key=='up' then
                for _,e in ipairs(path.outputs) do
                    if e.qdma==found.qdma and e.channel==found.channel then
                        return false,'WAN 与 LAN 共享 QDMA 通道，不能单独限速'
                    end
                end
            end
        end
    end
    return true
end
return T
