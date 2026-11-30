-- Duskwood: Mistmantle Prowler (276246) spawned far too often inside Darkshire. The pooled spawn rows restored with the
-- Forever quest data in 2026_11_05_99 put five of the mob's nine possible positions in the immediate town cluster. One,
-- guid 42000094 at uiMap 1431 77.5, 44.2, is effectively on top of the Darkshire flight master (77.6, 44.4); 42000092
-- and 42000095 are also inside town. Pool 1400011 spawns one prowler at a time, so those rows made town-center spawns a
-- large part of the intended distribution rather than an occasional edge case.
--
-- The town and zone-wide positions look like player-trace noise from the Prowler's short-lived free-roaming/player-hunting
-- behavior. Official Forever players reported that behavior as a bug in early October, and later reports describe the
-- corrected mob as tethered around Mistmantle Manor. This matches the earlier Wowhead note that it spawns near Manor
-- Mistmantle and wanders in a semicircle behind it. Exact server spawn nodes are not public, so these are not represented
-- as sniff-perfect positions: they are nine points selected from the tight current observation arc behind/east of the manor,
-- avoiding Darkshire and the obvious kited/hunted sightings elsewhere in Duskwood.
--
-- Coordinates: uiMap 1431 positions converted through the vanilla Duskwood WorldMapArea bounds
-- (left 833.3333, right -1866.6666, top -9716.666, bottom -11516.666). Heights are the extracted terrain height at the
-- converted point, matching how the original rows were generated. All nine points were also checked against the local navmesh
-- with mmap_probe. The guids, entry, pool, respawn time, movement type and 5-yard wander radius are unchanged. Each statement
-- checks both guid and entry, so it only moves our own spawn rows. Safe to run again.

UPDATE `creature` SET `position_x` = -10252.526, `position_y` = -1338.007, `position_z` = 73.480 WHERE `guid` = 42000089 AND `id` = 276246; -- uiMap 1431 80.42, 29.77
UPDATE `creature` SET `position_x` = -10294.826, `position_y` = -1347.457, `position_z` = 56.546 WHERE `guid` = 42000090 AND `id` = 276246; -- uiMap 1431 80.77, 32.12
UPDATE `creature` SET `position_x` = -10251.626, `position_y` = -1360.147, `position_z` = 69.084 WHERE `guid` = 42000091 AND `id` = 276246; -- uiMap 1431 81.24, 29.72
UPDATE `creature` SET `position_x` = -10280.246, `position_y` = -1372.297, `position_z` = 62.346 WHERE `guid` = 42000092 AND `id` = 276246; -- uiMap 1431 81.69, 31.31
UPDATE `creature` SET `position_x` = -10310.666, `position_y` = -1375.267, `position_z` = 61.896 WHERE `guid` = 42000093 AND `id` = 276246; -- uiMap 1431 81.80, 33.00
UPDATE `creature` SET `position_x` = -10332.626, `position_y` = -1377.427, `position_z` = 64.131 WHERE `guid` = 42000094 AND `id` = 276246; -- uiMap 1431 81.88, 34.22
UPDATE `creature` SET `position_x` = -10257.566, `position_y` = -1392.547, `position_z` = 62.575 WHERE `guid` = 42000095 AND `id` = 276246; -- uiMap 1431 82.44, 30.05
UPDATE `creature` SET `position_x` = -10287.806, `position_y` = -1393.897, `position_z` = 62.682 WHERE `guid` = 42000096 AND `id` = 276246; -- uiMap 1431 82.49, 31.73
UPDATE `creature` SET `position_x` = -10339.646, `position_y` = -1409.017, `position_z` = 68.866 WHERE `guid` = 42000097 AND `id` = 276246; -- uiMap 1431 83.05, 34.61
