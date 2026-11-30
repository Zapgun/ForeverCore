-- Quests 167 "Oh Brother..." and 168 "Collecting Memories": the WotLK quest-POI import has the right X/Y
-- shapes for the undead wing outside the Deadmines instance portal, but no heights (Z=0). That wing sits
-- under the one-way back exit at -11340 / 1572 / 94, so the 1.60 navigation can send players to the back
-- exit instead of the Moonbrook mine entrance. Give the POI points the heights of the matching in-world
-- spawns (rounded to the integer values the POI packet carries): creatures 623/624/625 for the wing ring,
-- Foreman Thistlenettle (626), and Wilder Thistlenettle (656). Safe to run again.
UPDATE `quest_poi_points` SET `Z`=29 WHERE `QuestID`=167 AND `Idx1`=0 AND `Idx2`=0;
UPDATE `quest_poi_points` SET `Z`=100 WHERE `QuestID`=167 AND `Idx1`=1 AND `Idx2`=0;

UPDATE `quest_poi_points` SET `Z`=29 WHERE `QuestID`=168 AND `Idx1`=0 AND `Idx2`=0;
UPDATE `quest_poi_points` SET `Z`=35 WHERE `QuestID`=168 AND `Idx1`=0 AND `Idx2`=1;
UPDATE `quest_poi_points` SET `Z`=37 WHERE `QuestID`=168 AND `Idx1`=0 AND `Idx2`=2;
UPDATE `quest_poi_points` SET `Z`=36 WHERE `QuestID`=168 AND `Idx1`=0 AND `Idx2`=3;
UPDATE `quest_poi_points` SET `Z`=36 WHERE `QuestID`=168 AND `Idx1`=0 AND `Idx2`=4;
UPDATE `quest_poi_points` SET `Z`=36 WHERE `QuestID`=168 AND `Idx1`=0 AND `Idx2`=5;
UPDATE `quest_poi_points` SET `Z`=35 WHERE `QuestID`=168 AND `Idx1`=0 AND `Idx2`=6;
UPDATE `quest_poi_points` SET `Z`=34 WHERE `QuestID`=168 AND `Idx1`=0 AND `Idx2`=7;
UPDATE `quest_poi_points` SET `Z`=32 WHERE `QuestID`=168 AND `Idx1`=0 AND `Idx2`=8;
UPDATE `quest_poi_points` SET `Z`=29 WHERE `QuestID`=168 AND `Idx1`=0 AND `Idx2`=9;
UPDATE `quest_poi_points` SET `Z`=100 WHERE `QuestID`=168 AND `Idx1`=1 AND `Idx2`=0;
