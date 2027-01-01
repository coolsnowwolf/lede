-- SPDX-License-Identifier: GPL-2.0-only
-- Read the installed database via the same parser as NFQUEUE. Keep only
-- one page in memory. Neither the query nor a pathname comes from a shell.
local json=require 'luci.jsonc'
local limit=24
local function valid(n,max)
    return type(n)=='number' and n>=0 and n<=max and n%1==0
end
local function category(row,n)
    if n==nil then return true end
    for _,value in ipairs(row.categories) do if n==value then return true end end
    return false
end
local function catalog(filter)
    local offset=filter.offset
    local search=filter.search
    if offset==nil then offset=0 end
    if search==nil then search='' end
    assert(type(search)=='string' and #search<=192 and not search:find('%c'),'无效的检索词')
    assert(valid(offset,16384) and (filter.queue==nil or valid(filter.queue,7)) and
           (filter.category==nil or valid(filter.category,12)) and
           (filter.crc32==nil or valid(filter.crc32,4294967295)),'无效的应用库查询参数')
    search=search:lower()
    local exact=search:match('^#(%d+)$')
    local function matches(row)
        if filter.queue and row.queues[filter.queue+1]==0 then return false end
        if not category(row,filter.category) then return false end
        if exact then return row.id==tonumber(exact) end
        return search=='' or row.name:lower():find(search,1,true) or tostring(row.id):find(search,1,true)
    end
    local function stream(f)
        local bad='无法完整读取应用库，请检查已安装的 oaf.db'
        local header=json.parse(f:read('*l') or '')
        assert(header and valid(header.apps,16384),bad)
        assert(not filter.crc32 or header.crc32==filter.crc32,'应用库已变化，请刷新状态后重新检索')
        local result={rows={},total=0,offset=offset,limit=limit,crc32=header.crc32}
        for _=1,header.apps do
            local row=assert(json.parse(f:read('*l') or ''),bad)
            if matches(row) then
                result.total=result.total+1
                if result.total>offset and #result.rows<limit then
                    result.rows[#result.rows+1]=row
                end
            end
        end
        assert(f:read('*l')=='OK',bad)
        return result
    end
    local f=assert(io.popen('/usr/sbin/an-sqm-l7d --catalog /etc/an-sqm/oaf.db 2>/dev/null && echo OK'))
    local ok,result=pcall(stream,f)
    f:close()
    if not ok then error(result,0) end
    return result
end
return catalog
