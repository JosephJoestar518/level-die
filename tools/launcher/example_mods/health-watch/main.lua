-- Health Watch: a sample script mod (docs/FINAL_STEPS.md, "In-game menu: Lua script mods").
-- Runs at every field (60 a second, 120 with the 120 FPS mode). The game's memory is read with game.read8/16/32/f and
-- written with game.write8/16/32/f; game.log writes to this mod's log in the Mods tab and the game's log.

local PLAYER = 0x747A94 -- where the game keeps a pointer to Gene's object (0 between rooms)
local HEALTH = 0x54A    -- Gene's health, 16 bits, in that object

local last = nil
game.message("Health Watch is on", 3)

game.on_frame(function(field)
  if field % game.fields_per_second() ~= 0 then return end -- once a second is plenty
  local gene = game.read32(PLAYER)
  if gene == 0 then return end
  local health = game.read16(gene + HEALTH)
  if health ~= last then
    game.log("Gene's health: " .. health)
    last = health
  end
end)
