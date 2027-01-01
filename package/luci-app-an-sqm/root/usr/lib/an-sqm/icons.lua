-- SPDX-License-Identifier: GPL-2.0-only
-- Read-only RPC. A page contains only WebP / grid bytes from one validated
-- ZOAF pack, bounded for rpcd. Never accept a path or shell argument.
local json=require 'luci.jsonc'
local bin=require('nixio').bin
local function valid(x,max)
    return type(x)=='number' and x>=0 and x<=max and x%1==0
end
return function(req)
    local offset=req.offset
    assert(valid(req.crc32,4294967295) and valid(offset,524287) and offset%24576==0,'图标分块参数无效')
    local cmd=('/usr/sbin/an-sqm-l7d --icons /etc/an-sqm/oaf.db %d 2>/dev/null && echo OK'):format(offset)
    local f=assert(io.popen(cmd))
    local head=f:read('*l')
    local body=f:read(24580)
    f:close()
    local meta=json.parse(head or '')
    assert(meta and meta.offset==offset and meta.crc32==req.crc32 and
           valid(meta.sprite,262144) and valid(meta.grid,262144),'图标包不可读或数据库已变化')
    local size=math.min(meta.sprite+meta.grid-offset,24576)
    assert(size>=0 and body and #body==size+3 and body:sub(size+1)=='OK\n','图标数据不完整')
    meta.chunk=size>0 and bin.b64encode(body:sub(1,size)) or ''
    return meta
end
