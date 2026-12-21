-- CosmicCuddle — Character Services native provenance evidence request.
-- READ ONLY. Prefer a recent restored world database copy. No character/auth
-- database access, account data, credentials, writes, temporary tables or DDL.
-- Run with acore_world (or its restored copy) SELECTED in your SQL client.
-- Return all result grids including empty results/errors, privately.
-- A successful export does NOT certify actual gameplay or installed binaries.

SELECT '01 quest templates' AS evidence_section, q.*
FROM quest_template q
WHERE q.ID IN (8743,108743,108744,108745,108746,108747,108850,108855)
ORDER BY q.ID;

SELECT '02 quest addons' AS evidence_section, q.*
FROM quest_template_addon q
WHERE q.ID IN (8743,108743,108744,108745,108746,108747,108850,108855)
ORDER BY q.ID;

SELECT '03 quest availability and acceptance conditions' AS evidence_section, c.*
FROM conditions c
WHERE c.SourceTypeOrReferenceId IN (19,20)
  AND c.SourceEntry IN (8743,108743,108744,108745,108746,108747,108850,108855)
ORDER BY c.SourceTypeOrReferenceId,c.SourceEntry,c.ElseGroup,c.ConditionTypeOrReference,c.ConditionValue1;

SELECT '04 acquisition and turn-in relations' AS evidence_section, r.relation,r.id,r.quest
FROM (
 SELECT 'creature starter' AS relation,id,quest FROM creature_queststarter
 UNION ALL SELECT 'creature ender',id,quest FROM creature_questender
 UNION ALL SELECT 'gameobject starter',id,quest FROM gameobject_queststarter
 UNION ALL SELECT 'gameobject ender',id,quest FROM gameobject_questender
) r
WHERE r.quest IN (8743,108743,108744,108745,108746,108747,108850,108855)
ORDER BY r.quest,r.relation,r.id;

SELECT '05 known route NPC and raid creature templates' AS evidence_section,
 entry,name,difficulty_entry_1,difficulty_entry_2,difficulty_entry_3,
 KillCredit1,KillCredit2,npcflag,unit_flags,flags_extra,AIName,ScriptName
FROM creature_template
WHERE entry IN (15693,15818,15740,15741,15742,15589,15727)
ORDER BY entry;

SELECT '06 candidate spawn identities (all slots, not a runtime guarantee)' AS evidence_section,
 guid,id1,id2,id3,map,zoneId,areaId,spawnMask,phaseMask,
 position_x,position_y,position_z,orientation,spawntimesecs,MovementType,npcflag,unit_flags,ScriptName
FROM creature
WHERE id1 IN (15693,15818,15740,15741,15742,15589,15727)
   OR id2 IN (15693,15818,15740,15741,15742,15589,15727)
   OR id3 IN (15693,15818,15740,15741,15742,15589,15727)
   OR guid IN (650116,650117,650118,650123,650128,650133)
ORDER BY map,guid;

SELECT '07 AQ instance script mapping' AS evidence_section, i.*
FROM instance_template i WHERE i.map=531;

SELECT '08 encounter credit mapping' AS evidence_section, e.*
FROM instance_encounters e WHERE e.entry=717 OR e.creditEntry IN (15589,15727)
ORDER BY e.entry,e.creditType,e.creditEntry;

SELECT '09 direct creature and spawn SmartAI bindings' AS evidence_section, s.*
FROM smart_scripts s
WHERE s.source_type=0 AND (
 s.entryorguid IN (15693,15818,15740,15741,15742,15589,15727)
 OR s.entryorguid IN (
   SELECT -CAST(c.guid AS SIGNED) FROM creature c
   WHERE c.id1 IN (15693,15818,15740,15741,15742,15589,15727)
      OR c.id2 IN (15693,15818,15740,15741,15742,15589,15727)
      OR c.id3 IN (15693,15818,15740,15741,15742,15589,15727)
 ))
ORDER BY s.entryorguid,s.id;

-- This is a bounded static source catalogue, not a complete audit of all
-- scripts or other writers. No character eligibility/commissioning follows.
