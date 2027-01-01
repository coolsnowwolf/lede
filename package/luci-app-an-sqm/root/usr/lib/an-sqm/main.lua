-- SPDX-License-Identifier: GPL-2.0-only
package.path='/usr/lib/an-sqm/?.lua;'..package.path
local json=require 'luci.jsonc'
local R=require 'runtime'
local S=require 'stats'
local command=arg[1]
local function dispatch()
    if command=='config' then return {config=R.config()} end
    if command=='status' then return S.status() end
    if command=='history' then return S.history() end
    if command=='sample' then return S.sample() end
    if command=='flows' or command=='catalog' or command=='icons' or command=='probe' then
        local raw=arg[2]=='rpc' and (io.read(4097) or '') or ''
        assert(#raw<=4096,'检测参数过长')
        local req=raw~='' and assert(json.parse(raw)) or {}
        local filter=req.payload and req.payload~='' and assert(json.parse(req.payload)) or {}
        assert(type(filter)=='table','检测参数格式无效')
        if command=='probe' then return S.probe(filter) end
        if command=='icons' then return require('icons')(filter) end
        if command=='catalog' then return require('catalog')(filter) end
        return S.bind(filter)
    end
    if command=='reset' then return R.reset() end
    if R.read(R.run..'service-paused') then
        if command=='guard' or command=='reconcile' or command=='start' or command=='reload' then return {ok=false} end
    end
    if command=='guard' then R.recover('guard'); return R.guard() end
    if command=='import' then R.recover('import'); return R.import() end
    assert(({uploadcfg=true,upload=true,check=true,start=true,stop=true,reload=true,apply=true,reconcile=true})[command],
           '命令应为 config / status / history / probe / flows / catalog / icons / check / apply / start / stop / reload / reset / import')
    local req
    if command=='apply' or command=='check' or command=='upload' or command=='uploadcfg' then
        local raw=io.read(262145) or ''
        assert(#raw<=262144,'输入超过 256 KiB')
        if arg[2]=='rpc' then raw=assert(json.parse(raw)).payload end
        req=assert(json.parse(raw),'输入应为完整的 JSON 配置')
    end
    if command~='check' then
        local stopping=command=='apply' and type(req)=='table' and (req.enabled==false or req.db==false)
        R.recover(stopping and 'stop' or command)
    end
    if command=='upload' or command=='uploadcfg' then return R.upload(req,command=='uploadcfg') end
    return R.change(command,req)
end
local ok,out=pcall(dispatch)
if not ok then
    local message=tostring(out):gsub('^/usr/lib/an%-sqm/[%w%.]+:%d+: ','')
    out={error=message}
    if command=='guard' or command=='start' or command=='reload' or command=='reconcile' or R.read(R.run..'pending') then
        pcall(R.write,R.run..'error',message)
    end
end
print(json.stringify(out))
if not ok then os.exit(1) end
