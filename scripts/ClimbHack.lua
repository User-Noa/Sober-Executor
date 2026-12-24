-- ClimbHack — game-specific toolset for Climb Scary Worm Tower 3
-- Anti-fly bypass: adds a personal invisible "safety floor" that follows you,
-- so AntiFlyClient (support-floor check -> AntiFlyReport rollback) never flags.
--
-- Keys:  RightShift = Fly    RightControl = Speed walk    RightAlt = Slap Aura
-- Flags: getgenv().NoaTower.fly / .speed / .slapAura = true|false
-- Stop:  getgenv().NoaTower.stop()

local Players = game:GetService("Players")
local UIS = game:GetService("UserInputService")
local RS = game:GetService("RunService")
local ws = game:GetService("Workspace")
local lp = Players.LocalPlayer

if getgenv().NoaTower and type(getgenv().NoaTower.stop) == "function" then
  pcall(getgenv().NoaTower.stop)
end

local H = {
  fly = false,
  speed = false,
  slapAura = false,
  flySpeed = 60,
  speedVal = 28,
  spaceDown = false,
  ctrlDown = false,
  floor = nil,
  conns = {},
  origSizes = {},
  lastSlap = 0,
  lastAbility = 0,
  stopped = false,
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

local function mkConn(evt, fn, ...)
  local c = evt:Connect(fn, ...)
  table.insert(H.conns, c)
  return c
end

-- ---------------------------------------------------------- safety floor
local function ensureFloor()
  local folder = ws:FindFirstChild("PersistentRevengeSafetyFloors")
  if not folder then return nil end
  if not H.useFloor then
    if H.floor then pcall(function() H.floor:Destroy() end); H.floor = nil end
    local old = folder:FindFirstChild("NoaSafetyFloor")
    if old then pcall(function() old:Destroy() end) end
    return nil
  end
  if H.floor and H.floor.Parent == folder then return H.floor end
  local p = H.floor
  if not p or p.Parent ~= folder then
    p = folder:FindFirstChild("NoaSafetyFloor")
    if not p then
      p = Instance.new("Part")
      p.Name = "NoaSafetyFloor"
      p.Anchored = true
      p.CanCollide = true
      p.CanTouch = false
      p.CanQuery = true
      p.Transparency = 1
      p.Size = Vector3.new(40, 1, 40)
      p.Parent = folder
    end
    H.floor = p
  end
  return p
end

-- ---------------------------------------------------------- helpers
local function getRoot()
  lp = lp or Players.LocalPlayer
  if not lp then return nil, nil end
  local ch = lp.Character
  if not ch then return nil, nil end
  local hum = ch:FindFirstChildOfClass("Humanoid")
  local root = ch:FindFirstChild("HumanoidRootPart")
  if root then return root, hum end
  local torso = ch:FindFirstChild("UpperTorso") or ch:FindFirstChild("Torso")
  return torso, hum
end

local function isValidSlap(c)
  if not c or not c:IsA("Tool") then return false end
  if c.Name == "67 Slap" or c:GetAttribute("Fake") == true then return false end
  return c.Name == "Slap Hand" or c:FindFirstChild("Config") ~= nil
end
local function findSlapTool()
  lp = lp or Players.LocalPlayer
  if not lp then return nil end
  local ch = lp.Character
  if not ch then return nil end
  for _, c in ipairs(ch:GetChildren()) do
    if isValidSlap(c) then return c end
  end
  return nil
end

local function setNotice(msg)
  print("[NoaTower] " .. msg)
end

-- ---------------------------------------------------------- per-frame core
local function heartbeat(dt)
  if H.stopped then return end
  lp = lp or Players.LocalPlayer
  killAntiFly()
  local root, hum = getRoot()

  -- safety floor always under us (anti-fly bypass)
  local floor = ensureFloor()
  if floor and root then
    floor.CFrame = CFrame.new(root.Position.X, root.Position.Y - 6, root.Position.Z)
  end

  if root and hum and hum.Health > 0 then
    if H.fly then
      local dir = hum.MoveDirection
      local v = Vector3.new(dir.X, 0, dir.Z) * H.flySpeed
      if H.spaceDown then v = v + Vector3.new(0, H.flySpeed, 0) end
      if H.ctrlDown then v = v - Vector3.new(0, H.flySpeed, 0) end
      root.AssemblyLinearVelocity = v
      root.AssemblyAngularVelocity = Vector3.zero
    elseif H.spaceDown then
      local st = hum:GetState()
      if hum.FloorMaterial == Enum.Material.Air
        or st == Enum.HumanoidStateType.Freefall
        or st == Enum.HumanoidStateType.Jumping then
        root.AssemblyLinearVelocity = Vector3.new(root.AssemblyLinearVelocity.X, 65, root.AssemblyLinearVelocity.Z)
      end
    end

    if H.speed and not H.fly then
      local dir = hum.MoveDirection
      if dir.Magnitude > 0.05 then
        root.CFrame = root.CFrame + dir * H.speedVal * dt
      end
    end
  end

  -- slap aura
  if H.slapAura then
    local t = findSlapTool()
    if t then
      local handle = t:FindFirstChild("Handle") or t:FindFirstChild("Hand")
      if handle and handle:IsA("BasePart") then
        if not H.origSizes[handle] then
          H.origSizes[handle] = handle.Size
        end
        handle.Size = Vector3.new(34, 34, 34)
        handle.CanTouch = true
      end
      local cfg = t:FindFirstChild("Config")
      if cfg then
        local cd = cfg:FindFirstChild("Cooldown")
        local acd = cfg:FindFirstChild("AbilityCooldown")
        if cd then pcall(function() cd.Value = 0 end) end
        if acd then pcall(function() acd.Value = 0 end) end
      end
      local now = os.clock()
      if now - H.lastSlap > 0.25 then
        H.lastSlap = now
        pcall(function() t.Enabled = true; t:Activate() end)
      end
      if now - H.lastAbility > 0.6 then
        H.lastAbility = now
        local ae = t:FindFirstChild("AbilityEvent")
        if ae then
          pcall(function() ae.Sandboxed = true end)
          pcall(function() ae:FireServer() end)
        end
      end
    end
  else
    for handle, sz in pairs(H.origSizes) do
      if handle and handle.Parent then pcall(function() handle.Size = sz end) end
    end
  end
end

mkConn(RS.Heartbeat, heartbeat)

-- ---------------------------------------------------------- input
mkConn(UIS.InputBegan, function(input, processed)
  local k = input.KeyCode
  if k == Enum.KeyCode.RightShift then
    H.fly = not H.fly
    setNotice("Fly " .. (H.fly and "ON" or "OFF"))
  elseif k == Enum.KeyCode.RightControl then
    H.speed = not H.speed
    setNotice("SpeedWalk " .. (H.speed and "ON" or "OFF"))
  elseif k == Enum.KeyCode.RightAlt then
    H.slapAura = not H.slapAura
    setNotice("SlapAura " .. (H.slapAura and "ON" or "OFF"))
  end
  if k == Enum.KeyCode.Space then H.spaceDown = true end
  if k == Enum.KeyCode.LeftControl then H.ctrlDown = true end
end)

mkConn(UIS.InputEnded, function(input)
  local k = input.KeyCode
  if k == Enum.KeyCode.Space then H.spaceDown = false end
  if k == Enum.KeyCode.LeftControl then H.ctrlDown = false end
end)

-- keep a global reference so the script survives GC
local api = {}
api.__index = function(_, k)
  if k == "fly" then return H.fly end
  if k == "speed" then return H.speed end
  if k == "slapAura" then return H.slapAura end
  if k == "spaceDown" then return H.spaceDown end
  if k == "ctrlDown" then return H.ctrlDown end
  if k == "useFloor" then return H.useFloor end
  return nil
end
api.__newindex = function(_, k, v)
  if k == "fly" then H.fly = v and true or false
  elseif k == "speed" then H.speed = v and true or false
  elseif k == "slapAura" then H.slapAura = v and true or false
  elseif k == "flySpeed" then H.flySpeed = tonumber(v) or H.flySpeed
  elseif k == "speedVal" then H.speedVal = tonumber(v) or H.speedVal
  elseif k == "spaceDown" then H.spaceDown = v and true or false
  elseif k == "ctrlDown" then H.ctrlDown = v and true or false
  elseif k == "useFloor" then H.useFloor = v and true or false
  end
end
function api.stop()
  H.stopped = true
  for _, c in ipairs(H.conns) do pcall(function() c:Disconnect() end) end
  if H.floor then pcall(function() H.floor:Destroy() end) end
  for handle, sz in pairs(H.origSizes) do
    if handle and handle.Parent then pcall(function() handle.Size = sz end) end
  end
end
getgenv().NoaTower = setmetatable(api, api)

print("[NoaTower] Anti-fly bypass ON (safety floor) | RightShift=Fly | RightControl=Speed | RightAlt=SlapAura | RightAlt again off")
