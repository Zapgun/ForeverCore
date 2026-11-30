-- Retired local migration: upstream 0.1.40's corrected Westfall sellsword migration
-- (2026_11_25_30_world_forever_westfall_sellsword.sql) now owns the Murgen Flintlock
-- template and spawns him under broker-range guid 61100039.
--
-- This file remains only to clean up the temporary local spawn guid 61100300 on
-- databases that ran the original version of this migration. Do not recreate the
-- template here; upstream deletes and rebuilds entry 6110030 itself. Safe to run again.

DELETE FROM `creature` WHERE `guid`=61100300;
