-- HTTP/1.1 pipelining script (depth 16) matching TechEmpower plaintext setup.
local depth = 16
local reqs = {}
function init(args)
  if args[1] then depth = tonumber(args[1]) end
  local r = wrk.format()
  for i = 1, depth do
    reqs[i] = r
  end
end
function request()
  return table.concat(reqs)
end