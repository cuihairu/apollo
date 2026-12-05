-- contract_handlers.lua — contract-routing handler surface (placeholder module,
-- filled in by the gameplay batch).
--
-- Why global functions: load_contract's route-integrity gate goes through
-- resolve_handler — a bare name (no dot) resolves as a Lua global, while a
-- dotted path supports only one level, module.func (scripting-lua §3.4).
-- Contract route handler names are message names (emitted by apollo_gen), so
-- each one is defined as a global. The load gate checks existence only, not
-- semantics.
--
-- Sync discipline: every reflect message apollo_gen adds is a new route, and
-- this file must gain a matching line — tests/test_contract_handlers.cpp reads
-- the golden contract plus this file over the full load path to run the gate,
-- so a missing line turns it red. The gameplay batch fills in bodies by message
-- semantics (currently all are no-op placeholders).
-- Migration surface: global names are the load gate's bare-name resolution
-- surface; moving to module tables (module-private state lives in the module
-- table, not _G, §3.1) comes with the §3.1 module loader batch.
session_up = function() end
session_down = function() end
session_moved = function() end
session_kicked = function() end
directory_snapshot_request = function() end
directory_snapshot_reply = function() end
gateway_client_disconnect = function() end
session_resume_request = function() end
session_resume_reply = function() end
gateway_assign_request = function() end
gateway_assign_response = function() end
player_activate_request = function() end
player_activate_response = function() end
player_bind_session_request = function() end
player_bind_session_response = function() end
player_assign_world_request = function() end
player_assign_world_response = function() end
player_resolve_route_request = function() end
player_resolve_route_response = function() end
instance_spawn_request = function() end
instance_spawn_reply = function() end
battle_input = function() end
battle_state_sync = function() end
battle_result = function() end
cell_create_entity = function() end
cell_destroy_entity = function() end
cell_entity_move = function() end
cell_cross_border = function() end
cell_skill_cast = function() end
cell_intent_ack = function() end
logger_line_push = function() end
metrics_snapshot = function() end
internal_envelope = function() end
player_freeze_request = function() end
player_freeze_reply = function() end
player_snapshot_request = function() end
player_snapshot_reply = function() end
player_handoff_request = function() end
player_handoff_reply = function() end
rpc_request = function() end
rpc_response = function() end
player_migrate_request = function() end
player_migrate_reply = function() end
debug_eval_request = function() end
debug_eval_result = function() end
client_deliver = function() end
party_create_intent = function() end
party_join_intent = function() end
party_leave_intent = function() end
squad_launch_intent = function() end
squad_enter_intent = function() end
squad_start_intent = function() end
squad_kill_intent = function() end
module_rollout_request = function() end
module_rollout_reply = function() end
gateway_drain_request = function() end
gateway_drain_reply = function() end
world_drain_request = function() end
world_drain_reply = function() end
player_score_credit_request = function() end
player_score_credit_reply = function() end
cell_register_request = function() end
cell_register_reply = function() end
cell_space_assign = function() end
cell_retire_request = function() end
service_register_request = function() end
service_register_reply = function() end
cell_retire_reply = function() end
cell_space_report = function() end
cell_space_reclaim_done = function() end
space_create_request = function() end
space_create_reply = function() end
space_position_projection = function() end
squad_validation_request = function() end
squad_validation_reply = function() end
squad_capacity_request = function() end
squad_capacity_grant = function() end
squad_credential_bundle = function() end
