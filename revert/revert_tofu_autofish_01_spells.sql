-- Revert of data/sql/db-world/tofu_autofish_01_spells.sql (mod-autofish Tofu fork). Schema: acore_world. Run by hand after removing the module, then restart the worldserver.
-- Characters keep spell 900020 in character_spell until it is removed there; the module removes nothing once it is gone. Optional cleanup (acore_characters, after a backup): DELETE FROM character_spell WHERE spell = 900020; DELETE FROM character_aura WHERE spell = 900021;
-- Check: SELECT COUNT(*) FROM spell_dbc WHERE ID IN (900020, 900021);  -- 0
DELETE FROM `spell_script_names` WHERE `spell_id` IN (900020, 900021);
DELETE FROM `spell_dbc` WHERE `ID` IN (900020, 900021);
