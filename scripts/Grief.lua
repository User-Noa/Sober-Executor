-- GriefAll — teleport-slap every player in the server (Climb Scary Worm Tower 3)
-- Requires: Slap Hand equipped (or any tool with Config / AbilityEvent in Character)
-- Keys:  End = toggle grief-loop on/off
-- Flags: getgenv().NoaGrief.active = true|false   |  .interval = 0.3
-- Stop:  getgenv().NoaGrief.stop()

local Players = game:GetService("Players")
local UIS = game:GetService("UserInputService")
local RS = game:GetService("RunService")
local ws = game:GetService("Workspace")
local lp = Players.LocalPlayer

if getgenv().NoaGrief and type(getgenv().NoaGrief.stop) == "function" then
  pcall(getgenv().NoaGrief.stop)
end

local G = {
  active = false,
  interval = 0.3,
  nextAt = 0,
  idx = 0,
  floor = nil,
  conns = {},
  origSizes = {},
  stopped = false,
  hits = 0,
  step = 3.0,
  target = nil,
  vim = nil,
  hitAt = 0,
  useFloor = false,
}


local function killAntiFly()
  lp = lp or Players.LocalPlayer
  local ps = lp and lp:FindFirstChild("PlayerScripts")
  local sp = game:GetService("StarterPlayer"):FindFirstChild("StarterPlayerScripts")
  for _, c in ipairs({ ps and ps:FindFirstChild("AntiFlyClient"), sp and sp:FindFirstChild("AntiFlyClient") }) do
    if c then pcall(function() c:Destroy() end) end
  end
end

local function conn(evt, fn)
  local c = evt:Connect(fn)
  table.insert(G.conns, c)
  return c
end

local function ensureFloor()
  local folder = ws:FindFirstChild("PersistentRevengeSafetyFloors")
  if not folder then return nil end
  if not G.useFloor then
    if G.floor then pcall(function() G.floor:Destroy() end); G.floor = nil end
    local old = folder:FindFirstChild("NoaGriefFloor")
    if old then pcall(function() old:Destroy() end) end
    return nil
  end
  local p = G.floor
  if not p or p.Parent ~= folder then
    p = folder:FindFirstChild("NoaGriefFloor")
    if not p then
      p = Instance.new("Part")
      p.Name = "NoaGriefFloor"
      p.Anchored = true
      p.CanCollide = true
      p.CanTouch = false
      p.CanQuery = true
      p.Transparency = 1
      p.Size = Vector3.new(30, 1, 30)
      p.Parent = folder
    end
    G.floor = p
  end
  return p
end

local function isValidSlap(c)
  if not c or not c:IsA("Tool") then return false end
  if c.Name == "67 Slap" or c:GetAttribute("Fake") == true then return false end
  return c.Name == "Slap Hand" or c:FindFirstChild("Config") ~= nil
end
local function getSlap()
  lp = lp or Players.LocalPlayer
  if not lp then return nil, nil end
  local ch = lp.Character
  if not ch then return nil, nil end
  for _, c in ipairs(ch:GetChildren()) do
    if isValidSlap(c) then return c, ch end
  end
  local hum = ch:FindFirstChildOfClass("Humanoid")
  local bp = lp:FindFirstChild("Backpack")
  if hum and bp then
    for _, c in ipairs(bp:GetChildren()) do
      if isValidSlap(c) then
        pcall(function() ch.Sandboxed = true end)
        pcall(function() hum:EquipTool(c) end)
        return c, ch
      end
    end
  end
  return nil, ch
end

local function targets()
  lp = lp or Players.LocalPlayer
  local out = {}
  for _, p in ipairs(Players:GetPlayers()) do
    if p ~= lp then
      local ch = p.Character
      local r = ch and ch:FindFirstChild("HumanoidRootPart")
      local h = ch and ch:FindFirstChildOfClass("Humanoid")
      if r and h and h.Health > 0 then
        out[#out + 1] = { player = p, root = r, hum = h }
      end
    end
  end
  return out
end

local function getVim()
  if not G.vim then G.vim = Instance.new("VirtualInputManager") end
  return G.vim
end

local function click()
  local vim = getVim()
  local vp = workspace.CurrentCamera.ViewportSize
  local x, y = vp.X / 2, vp.Y / 2
  pcall(function() vim:SendMouseButtonEvent(x, y, 0, true, nil, 0) end)
  pcall(function() vim:SendMouseButtonEvent(x, y, 0, false, nil, 0) end)
end

local function prepTool(tool)
  local handle = tool:FindFirstChild("Handle") or tool:FindFirstChild("Hand")
  if handle and handle:IsA("BasePart") then
    if not G.origSizes[handle] then G.origSizes[handle] = handle.Size end
    handle.Size = Vector3.new(16, 16, 16)
    handle.CanTouch = true
  end
  local cfg = tool:FindFirstChild("Config")
  if cfg then
    local cd = cfg:FindFirstChild("Cooldown")
    local acd = cfg:FindFirstChild("AbilityCooldown")
    if cd then pcall(function() cd.Value = 0 end) end
    if acd then pcall(function() acd.Value = 0 end) end
  end
  pcall(function() tool.Enabled = true end)
end

local function strike(tool, targetRoot)
  prepTool(tool)
  click()
  local ae = tool:FindFirstChild("AbilityEvent")
  if ae then
    pcall(function() ae.Sandboxed = true end)
    pcall(function() ae:FireServer() end)
  end
  G.hits = G.hits + 1
end

local function tick()
  if G.stopped then return end
  lp = lp or Players.LocalPlayer
  local tool, ch = getSlap()
  local root = ch and ch:FindFirstChild("HumanoidRootPart")
  local floor = ensureFloor()
  if floor and root then
    floor.CFrame = CFrame.new(root.Position.X, root.Position.Y - 6, root.Position.Z)
  end
  if not G.active or not root or not tool then
    G.target = nil
    G.hitAt = 0
    return
  end
  local now = os.clock()
  killAntiFly()

  if not G.target then
    if now < G.nextAt then return end
    local ts = targets()
    if #ts == 0 then return end
    G.idx = (G.idx % #ts) + 1
    G.target = ts[G.idx]
    G.hitAt = 0
  end

  local t = G.target
  local tch = t.player.Character
  local tr = tch and tch:FindFirstChild("HumanoidRootPart")
  local th = tch and tch:FindFirstChildOfClass("Humanoid")
  if not tr or not th or th.Health <= 0 then
    G.target = nil
    G.hitAt = 0
    G.nextAt = now + 0.05
    return
  end

  if G.hitAt == 0 then
    root.AssemblyLinearVelocity = Vector3.zero
    root.CFrame = tr.CFrame
    G.hitAt = now + 0.12
    return
  end
  if now < G.hitAt then
    root.CFrame = tr.CFrame
    return
  end
  root.CFrame = tr.CFrame
  strike(tool, tr)
  G.hitAt = 0
  G.target = nil
  G.nextAt = now + G.interval
end

conn(RS.Heartbeat, tick)

conn(UIS.InputBegan, function(input, processed)
  if input.KeyCode == Enum.KeyCode.End then
    G.active = not G.active
    print("[NoaGrief] " .. (G.active and "ON — teleport-slapping everyone" or "OFF"))
  end
end)

local api = {}
api.__index = function(_, k)
  if k == "active" then return G.active end
  if k == "interval" then return G.interval end
  if k == "step" then return G.step end
  if k == "useFloor" then return G.useFloor end
  if k == "hits" then return G.hits end
  return nil
end
api.__newindex = function(_, k, v)
  if k == "active" then G.active = v and true or false
  elseif k == "interval" then G.interval = math.max(0.1, tonumber(v) or G.interval)
  elseif k == "step" then G.step = math.max(1.2, math.min(20, tonumber(v) or G.step))
  elseif k == "useFloor" then G.useFloor = v and true or false end
end
function api.stop()
  G.stopped = true
  for _, c in ipairs(G.conns) do pcall(function() c:Disconnect() end) end
  if G.floor then pcall(function() G.floor:Destroy() end) end
  for h, sz in pairs(G.origSizes) do
    if h and h.Parent then pcall(function() h.Size = sz end) end
  end
end
getgenv().NoaGrief = setmetatable(api, api)
print("[NoaGrief] ready — press End or set getgenv().NoaGrief.active = true (Slap Hand in hand)")
