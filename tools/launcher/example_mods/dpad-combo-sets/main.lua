-- D-pad Combo Sets: the "switch combo" part of the PCSX2 codes CODEPATCH+SWITCHCOMBO AMAZING GOD HAND 10, as a script.
-- Those codes wrote a set of moves into Gene's combo slots at every frame while a d-pad direction was held alone; this
-- writes the set once when the direction is pressed alone, and says which set is on. The move numbers are the codes'.

local PAD = 0x5E8142 -- the game's buttons for player 1, 16 bits, a bit at 0 for each button held

-- Gene's slots: the six Square combo moves, then Triangle, Cross, Down+Square, Down+Triangle and Down+Cross.
local SLOTS = {0x568880, 0x568884, 0x568888, 0x56888C, 0x568890, 0x568894,
               0x5688A4, 0x5688C8, 0x5688EC, 0x568910, 0x568934}

-- The pad's value with only that direction held, and its moves, in the order of SLOTS.
local SETS = {
  {name = "Up",    pad = 0xFFEF, moves = {0x40, 0x41, 0x20, 0x1B, 0x4B, 0x4F, 0x4D, 0x34, 0x19, 0x24, 0x46}},
  {name = "Down",  pad = 0xFFBF, moves = {0x41, 0x13, 0x2A, 0x6D, 0x4E, 0x33, 0x36, 0x38, 0x4C, 0x39, 0x52}},
  {name = "Left",  pad = 0xFF7F, moves = {0x1B, 0x2B, 0x5C, 0x20, 0x50, 0x2F, 0x2D, 0x44, 0x51, 0x3E, 0x53}},
  {name = "Right", pad = 0xFFDF, moves = {0x13, 0x40, 0x43, 0x2A, 0x3A, 0x3F, 0x42, 0x35, 0x21, 0x4E, 0x4A}},
}

local previous = 0xFFFF
game.on_frame(function()
  local pad = game.read16(PAD)
  if pad ~= previous then
    for _, set in ipairs(SETS) do
      if pad == set.pad then
        for i, slot in ipairs(SLOTS) do
          game.write32(slot, set.moves[i])
        end
        game.message("Combo set: " .. set.name, 2)
        game.log("Combo set " .. set.name .. " on")
      end
    end
    previous = pad
  end
end)
