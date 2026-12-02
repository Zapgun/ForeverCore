-- Classic 1.60 quest map: remove static turn-in pins whose only creature ender patrols.
-- The WotLK quest-POI backfill in 2026_10_09_01 stores each turn-in as one fixed coordinate. For a waypoint NPC that is
-- only wherever the original capture happened to catch the NPC on its patrol. The client then shows two markers at close
-- range: the static backfilled pin at a patrol point, and the live completion marker on the NPC itself. No fixed coordinate
-- can stay centered on a moving ender, so the static pin has to go in the unambiguous case targeted here:
--   * the quest has exactly one turn-in POI row;
--   * the quest has exactly one creature ender and no gameobject ender;
--   * that creature entry has exactly one spawn; and
--   * that spawn uses waypoint movement.
-- Only rows from the classic WotLK backfill (VerifiedBuild 12340) are considered. On the current world data this matches
-- 99 quests, including the Duskwood "Worgen in the Woods" quests ending at Calor. CLUCK! deliberately does not match:
-- its many turn-in pins are alternative chicken locations, not one redundant pin for a single patrolling ender.
-- Safe to run again.

DROP TEMPORARY TABLE IF EXISTS `tmp_patrolling_ender_turnin_poi`;
CREATE TEMPORARY TABLE `tmp_patrolling_ender_turnin_poi` (
    `QuestID` int NOT NULL,
    `BlobIndex` int NOT NULL,
    `Idx1` int NOT NULL,
    PRIMARY KEY (`QuestID`, `BlobIndex`, `Idx1`)
);

INSERT INTO `tmp_patrolling_ender_turnin_poi` (`QuestID`, `BlobIndex`, `Idx1`)
SELECT `questPoi`.`QuestID`, `questPoi`.`BlobIndex`, `questPoi`.`Idx1`
FROM `quest_poi` `questPoi`
WHERE `questPoi`.`ObjectiveIndex` = -1
  AND `questPoi`.`VerifiedBuild` = 12340
  AND (
      SELECT COUNT(*)
      FROM `quest_poi` `turninPoi`
      WHERE `turninPoi`.`QuestID` = `questPoi`.`QuestID`
        AND `turninPoi`.`ObjectiveIndex` = -1
  ) = 1
  AND (
      SELECT COUNT(*)
      FROM `creature_questender` `creatureEnder`
      WHERE `creatureEnder`.`quest` = `questPoi`.`QuestID`
  ) = 1
  AND NOT EXISTS (
      SELECT 1
      FROM `gameobject_questender` `objectEnder`
      WHERE `objectEnder`.`quest` = `questPoi`.`QuestID`
  )
  AND EXISTS (
      SELECT 1
      FROM `creature_questender` `ender`
      WHERE `ender`.`quest` = `questPoi`.`QuestID`
        AND (
            SELECT COUNT(*)
            FROM `creature` `spawnCount`
            WHERE `spawnCount`.`id` = `ender`.`id`
        ) = 1
        AND EXISTS (
            SELECT 1
            FROM `creature` `patrolSpawn`
            WHERE `patrolSpawn`.`id` = `ender`.`id`
              AND `patrolSpawn`.`MovementType` = 2
        )
  );

DELETE `questPoi`
FROM `quest_poi` `questPoi`
JOIN `tmp_patrolling_ender_turnin_poi` `patrolPoi`
  ON `patrolPoi`.`QuestID` = `questPoi`.`QuestID`
 AND `patrolPoi`.`BlobIndex` = `questPoi`.`BlobIndex`
 AND `patrolPoi`.`Idx1` = `questPoi`.`Idx1`;

DELETE `poiPoint`
FROM `quest_poi_points` `poiPoint`
JOIN `tmp_patrolling_ender_turnin_poi` `patrolPoi`
  ON `patrolPoi`.`QuestID` = `poiPoint`.`QuestID`
 AND `patrolPoi`.`Idx1` = `poiPoint`.`Idx1`;

DROP TEMPORARY TABLE `tmp_patrolling_ender_turnin_poi`;
