-- SPDX-License-Identifier: GPL-2.0-only
-- Keep counters exact through Lua 5.1 and json-c. Check individual kernel
-- counters before doing arithmetic. Sums may exceed the range of one u64.
local M={}
function M.u64(x)
    return type(x)=='string' and x:match('^%d+$') and (#x==1 or x:sub(1,1)~='0') and
           (#x<20 or (#x==20 and x<='18446744073709551615'))
end
function M.plus(a,b)
    local carry,sum=0,''
    for i=1,math.max(#a,#b) do
        local c=carry+(i<=#a and a:byte(-i) or 48)+(i<=#b and b:byte(-i) or 48)-96
        carry=c>=10 and 1 or 0
        sum=string.char(48+c-10*carry)..sum
    end
    return carry==1 and '1'..sum or sum
end

function M.delta(a,b)
    if not M.u64(a) or not M.u64(b) or #a>#b or (#a==#b and a>b) then return end
    a=string.rep('0',#b-#a)..a
    local out,borrow='',0
    for i=#b,1,-1 do
        local d=b:byte(i)-a:byte(i)-borrow
        borrow=d<0 and 1 or 0
        out=string.char(48+d+10*borrow)..out
    end
    return out:match('[1-9]%d*$') or '0'
end
-- A nonempty observation must account for at least one byte per packet.
-- Keep the comparison exact even at UINT64_MAX.
function M.growth(packets,bytes)
    return M.u64(packets) and M.u64(bytes) and packets~='0' and
           (#bytes>#packets or (#bytes==#packets and bytes>=packets))
end
return M
