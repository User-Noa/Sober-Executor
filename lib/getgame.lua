local p = game.PlaceId
local r = HttpGet("https://apis.roblox.com/universes/v1/places/" .. tostring(p) .. "/universe")
local u = tonumber(tostring(r):match('"universeId"%s*:%s*(%d+)')) or 0
local title = "Place " .. tostring(p)
if u > 0 then
  local ok, g = pcall(function() return HttpGet("https://games.roblox.com/v1/games?universeIds=" .. u) end)
  if ok then
    local n = tostring(g):match('"name"%s*:%s*"([^"]+)"')
    if n then title = n end
  end
end
print("__NC_SAVE__\t" .. tostring(p) .. "\t" .. tostring(u) .. "\t" .. title)
