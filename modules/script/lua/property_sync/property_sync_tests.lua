-- property_sync_tests.lua — test suite for property_sync.lua (dispatch
-- APOLLO-LUASYNC-001). Pure-assert script: every case prints its name and
-- fails fast with error() (the C++ gtest bridge surfaces the message).
--
-- Case matrix (dispatch: >= 12 cases):
--   visibility 4 classes x observer kinds, observer churn (attach/detach/
--   reattach), reliable vs unreliable, bucket throttling, owned direct path,
--   deep leaf writes, snapshot/incremental consistency, persistence channel.

local PS = property_sync

local g_pass = 0
local g_case = ""

local function case(name, fn)
    g_case = name
    fn()
    g_pass = g_pass + 1
end

local function assert_eq(actual, expected, msg)
    if actual ~= expected then
        error(g_case .. ": " .. msg .. " — expected " ..
              tostring(expected) .. ", got " .. tostring(actual))
    end
end

local function assert_true(cond, msg)
    if not cond then
        error(g_case .. ": " .. msg)
    end
end

local function assert_error(prefix, fn, msg)
    local ok, err = pcall(fn)
    if ok then
        error(g_case .. ": " .. msg .. " — expected an error, none raised")
    end
    if string.sub(err, 1, string.len(prefix)) ~= prefix then
        error(g_case .. ": " .. msg .. " — wrong error: " .. err)
    end
end

local function deep_equal(a, b)
    if type(a) == "table" and type(b) == "table" then
        for k, v in pairs(a) do
            if not deep_equal(v, b[k]) then
                return false
            end
        end
        for k in pairs(b) do
            if a[k] == nil then
                return false
            end
        end
        return true
    end
    return a == b
end

local function assert_view_equal(view, replica, msg)
    if not deep_equal(view, replica) then
        error(g_case .. ": " .. msg ..
              " — replica diverges from authoritative view")
    end
end

-- Shared schema: two buckets (fast=2, slow=4; implicit normal=1), one prop
-- per visibility class plus unreliable and structured cases.
local SCHEMA_SPEC = {
    buckets = { fast = { period = 2 }, slow = { period = 4 } },
    props = {
        hp     = { visibility = "cell_public",  reliable = true,  bucket = "fast" },
        pos    = { visibility = "cell_public",  reliable = false, bucket = "fast" },
        gold   = { visibility = "own_client",   reliable = true,  bucket = "normal",
                   persistent = true },
        title  = { visibility = "other_client", reliable = true,  bucket = "slow" },
        dbnote = { visibility = "base_public",  reliable = true,  bucket = "normal",
                   persistent = true },
        secret = { visibility = "private",      reliable = true,  bucket = "normal" },
        skills = { visibility = "cell_public",  reliable = true,  bucket = "slow",
                   layout = { "id", "level" } },
    },
}

local function build_world()
    local sync = PS.new_sync(PS.define_schema(SCHEMA_SPEC))
    local e1 = sync:add_entity(PS.new_entity(sync, "e1", "alice", {
        hp = 100,
        pos = 0,
        gold = 10,
        title = "none",
        dbnote = "seed",
        secret = "key",
        skills = { { id = 1, level = 1 }, { id = 2, level = 2 } },
    }))
    sync:observe("alice", "own_client", "e1")
    sync:observe("bob", "other_client", "e1")
    sync:observe("basesrv", "base", "e1")
    return sync, e1
end

-- tick+deliver helper: everyone gets their mailbox applied
local function step(sync)
    sync:tick()
    local counts = {}
    for obs in pairs(sync.mailboxes) do
        counts[obs] = sync:deliver(obs)
    end
    return counts
end

-- --------------------------------------------------------------- cases

case("schema_validation_rejects_bad_metadata", function()
    assert_error("property_sync:", function()
        PS.define_schema({ props = { x = { visibility = "nope" } } })
    end, "unknown visibility must fail")
    assert_error("property_sync:", function()
        PS.define_schema({
            buckets = { fast = { period = 2 } },
            props = { x = { visibility = "cell_public", bucket = "slow" } },
        })
    end, "undeclared bucket must fail")
    assert_error("property_sync:", function()
        PS.define_schema({ props = { x = { visibility = "cell_public",
                                           layout = {} } } })
    end, "empty layout must fail")
    assert_error("property_sync:", function()
        PS.define_schema({ props = { x = { visibility = "cell_public",
                                           layout = { "a", "a" } } } })
    end, "duplicate layout field must fail")
    local sync = PS.new_sync(PS.define_schema(SCHEMA_SPEC))
    local e1 = sync:add_entity(PS.new_entity(sync, "e1", nil))
    assert_error("property_sync:", function() e1:set("nope", 1) end,
                 "undeclared write must fail")
    assert_error("property_sync:", function() e1:get("nope") end,
                 "undeclared read must fail")
end)

case("schema_defaults_and_bucket_periods", function()
    local schema = PS.define_schema(SCHEMA_SPEC)
    assert_eq(schema.props.gold.reliable, true, "gold declared reliable")
    assert_eq(schema.props.pos.reliable, false, "pos declared unreliable")
    assert_eq(schema.props.hp.persistent, false, "hp not persistent")
    assert_eq(schema.props.gold.persistent, true, "gold persistent")
    assert_eq(schema.props.gold.period, 1, "normal bucket defaults period 1")
    assert_eq(schema.props.hp.period, 2, "fast bucket period 2")
    assert_eq(schema.props.title.period, 4, "slow bucket period 4")
    assert_eq(#schema.props.skills.layout, 2, "skills layout width")
end)

case("write_api_misuse_is_rejected", function()
    local sync, e1 = build_world()
    assert_error("property_sync:", function() e1:set("skills", {}) end,
                 "set on structured prop must fail")
    assert_error("property_sync:", function() e1:set_leaf("hp", 1, "id", 1) end,
                 "set_leaf on scalar prop must fail")
    assert_error("property_sync:", function() e1:set("hp", nil) end,
                 "nil scalar write must fail")
    assert_error("property_sync:", function() e1:set_leaf("skills", 9, "id", 1) end,
                 "slot out of range must fail")
    assert_error("property_sync:", function() e1:set_leaf("skills", 1, "nope", 1) end,
                 "undeclared field must fail")
    assert_error("property_sync:", function() e1:resize("skills", -1) end,
                 "negative resize must fail")
    assert_error("property_sync:", function() e1:resize("hp", 2) end,
                 "resize on scalar must fail")
    sync:add_entity(PS.new_entity(sync, "e2", nil))
    assert_error("property_sync:", function()
        sync:add_entity(PS.new_entity(sync, "e2", nil))
    end, "duplicate entity id must fail")
end)

case("observe_api_misuse_is_rejected", function()
    local sync = PS.new_sync(PS.define_schema(SCHEMA_SPEC))
    sync:add_entity(PS.new_entity(sync, "e1", "alice"))
    assert_error("property_sync:", function()
        sync:observe("mallory", "own_client", "e1")
    end, "own_client observe by non-owner must fail")
    assert_error("property_sync:", function()
        sync:observe("bob", "ghost", "e1")
    end, "unknown kind must fail")
    assert_error("property_sync:", function()
        sync:observe("bob", "other_client", "e99")
    end, "unknown entity must fail")
end)

case("cell_public_reaches_own_and_other_not_base", function()
    local sync, e1 = build_world()
    step(sync)  -- attach snapshots
    e1:set("hp", 80)
    step(sync)
    assert_eq(sync.replicas.alice.e1.hp, 80, "own sees cell_public")
    assert_eq(sync.replicas.bob.e1.hp, 80, "other sees cell_public")
    assert_true(sync.replicas.basesrv.e1.hp == nil, "base must not see cell_public")
end)

case("own_client_exclusive_hidden_from_others", function()
    local sync, e1 = build_world()
    step(sync)
    e1:set("gold", 500)
    step(sync)
    assert_eq(sync.replicas.alice.e1.gold, 500, "owner sees own_client prop")
    assert_true(sync.replicas.bob.e1.gold == nil, "other must not see own_client")
    assert_true(sync.replicas.basesrv.e1.gold == nil, "base must not see own_client")
end)

case("other_client_exclusive_hidden_from_owner", function()
    local sync, e1 = build_world()
    step(sync)
    e1:set("title", "champion")  -- slow bucket (period 4)
    step(sync)
    step(sync)
    step(sync)  -- tick 4: slow due
    assert_eq(sync.replicas.bob.e1.title, "champion", "other sees other_client")
    assert_true(sync.replicas.alice.e1.title == nil, "owner must not see other_client")
    assert_true(sync.replicas.basesrv.e1.title == nil, "base must not see other_client")
end)

case("base_public_reaches_base_only", function()
    local sync, e1 = build_world()
    step(sync)
    e1:set("dbnote", "audit-42")
    step(sync)
    assert_eq(sync.replicas.basesrv.e1.dbnote, "audit-42", "base sees base_public")
    assert_true(sync.replicas.alice.e1.dbnote == nil, "own must not see base_public")
    assert_true(sync.replicas.bob.e1.dbnote == nil, "other must not see base_public")
end)

case("private_stays_authoritative_only", function()
    local sync, e1 = build_world()
    step(sync)
    e1:set("secret", "rotated")
    step(sync)
    for obs in pairs(sync.replicas) do
        assert_true(sync.replicas[obs].e1.secret == nil,
                    "no observer may see private prop (" .. obs .. ")")
    end
    assert_eq(e1:get("secret"), "rotated", "authoritative state updated")
end)

case("midstream_attach_gets_full_snapshot", function()
    local sync = PS.new_sync(PS.define_schema(SCHEMA_SPEC))
    local e1 = sync:add_entity(PS.new_entity(sync, "e1", "alice", {
        hp = 100, gold = 10, title = "none", dbnote = "seed", secret = "k",
        pos = 0, skills = { { id = 1, level = 1 } },
    }))
    sync:observe("alice", "own_client", "e1")
    sync:observe("bob", "other_client", "e1")
    step(sync)
    -- four ticks of history bob never saw
    for i = 1, 4 do
        e1:set("hp", 100 + i)
        e1:set_leaf("skills", 1, "level", 10 + i)
        step(sync)
    end
    -- carol attaches midstream
    sync:observe("carol", "other_client", "e1")
    step(sync)
    local view = PS.authoritative_view(sync.schema, e1, "other")
    assert_view_equal(view, sync.replicas.carol.e1, "carol snapshot must equal view")
    assert_eq(sync.replicas.carol.e1.hp, 104, "snapshot carries latest value")
    assert_eq(sync.replicas.carol.e1.skills[1].level, 14, "snapshot carries leaf")
    -- and she tracks deltas afterwards (fast bucket period 2: due on even ticks)
    e1:set("hp", 200)
    step(sync)  -- tick 7: not due
    step(sync)  -- tick 8: fast bucket due
    assert_eq(sync.replicas.carol.e1.hp, 200, "post-attach delta reaches carol")
end)

case("snapshot_excludes_invisible_props", function()
    local sync = PS.new_sync(PS.define_schema(SCHEMA_SPEC))
    sync:add_entity(PS.new_entity(sync, "e1", "alice", {
        hp = 1, gold = 2, title = "t", dbnote = "d", secret = "s",
        pos = 0, skills = {},
    }))
    sync:observe("alice", "own_client", "e1")
    sync:observe("bob", "other_client", "e1")
    sync:observe("basesrv", "base", "e1")
    step(sync)
    local a, b, s = sync.replicas.alice.e1, sync.replicas.bob.e1,
                    sync.replicas.basesrv.e1
    assert_eq(a.hp, 1, "own snapshot has cell_public")
    assert_eq(a.gold, 2, "own snapshot has own_client")
    assert_true(a.title == nil, "own snapshot excludes other_client")
    assert_true(a.dbnote == nil, "own snapshot excludes base_public")
    assert_true(a.secret == nil, "own snapshot excludes private")
    assert_eq(b.hp, 1, "other snapshot has cell_public")
    assert_eq(b.title, "t", "other snapshot has other_client")
    assert_true(b.gold == nil and b.dbnote == nil and b.secret == nil,
                "other snapshot excludes non-visible")
    assert_eq(s.dbnote, "d", "base snapshot has base_public")
    assert_true(s.hp == nil and s.gold == nil and s.title == nil and s.secret == nil,
                "base snapshot excludes non-visible")
end)

case("reliable_frames_apply_in_order", function()
    local sync, e1 = build_world()
    step(sync)
    for i = 1, 5 do
        e1:set("hp", i * 10)
        e1:set_leaf("skills", 1, "level", i)
        step(sync)
    end
    -- slow bucket (period 4) last fired on tick 4; drain through tick 8 so
    -- the final leaf write is guaranteed flushed
    step(sync)
    step(sync)
    assert_eq(sync.replicas.bob.e1.hp, 50, "reliable scalar final value")
    assert_eq(sync.replicas.bob.e1.skills[1].level, 5, "reliable leaf final value")
    assert_eq(sync.replica_seq.bob > 0, true, "reliable seq advanced")
    -- seq continuity was enforced silently by deliver() gap check
end)

case("unreliable_coalesces_to_latest_only", function()
    local sync, e1 = build_world()
    step(sync)
    e1:set("pos", 1)
    e1:set("pos", 2)
    e1:set("pos", 3)
    local counts = step(sync)
    assert_eq(counts.bob.unreliable, 1, "volatile path coalesces to one frame")
    assert_eq(sync.replicas.bob.e1.pos, 3, "latest value wins")
    e1:set("pos", 4)
    local counts2 = step(sync)  -- fast bucket period 2: due on even ticks;
    -- the write above lands on the next even tick, so counts may be 0 here
    if counts2.bob.unreliable == 0 then
        counts2 = step(sync)
    end
    assert_eq(sync.replicas.bob.e1.pos, 4, "next volatile update still arrives")
end)

case("bucket_throttle_holds_until_due", function()
    local sync, e1 = build_world()
    step(sync)  -- tick 1: snapshots (no deltas yet)
    e1:set("title", "slow-prop")  -- slow bucket, period 4
    e1:set("hp", 77)              -- fast bucket, period 2
    -- tick 2: fast due, slow not
    step(sync)
    assert_eq(sync.replicas.bob.e1.hp, 77, "fast bucket delivers on tick 2")
    -- bob saw title="none" in the tick-1 snapshot; the pre-write value must
    -- persist until the slow bucket is due
    assert_eq(sync.replicas.bob.e1.title, "none", "slow bucket holds on tick 2")
    step(sync)  -- tick 3: neither fast-relevant nor slow due
    assert_eq(sync.replicas.bob.e1.title, "none", "slow bucket holds on tick 3")
    step(sync)  -- tick 4: slow due (4 % 4 == 0)
    assert_eq(sync.replicas.bob.e1.title, "slow-prop",
              "slow bucket delivers on tick 4")
end)

case("owned_direct_path_leads_broadcast", function()
    local sync, e1 = build_world()
    step(sync)  -- tick 1: snapshots
    e1:set_leaf("skills", 2, "level", 99)  -- slow bucket (period 4)
    step(sync)  -- tick 2: own (period 1) flushes now
    assert_eq(sync.replicas.alice.e1.skills[2].level, 99,
              "owned client gets slow-bucket change next tick (direct path)")
    assert_true(sync.replicas.bob.e1.skills[2].level == 2,
                "broadcast observer still holds pre-write value at tick 2")
    step(sync)  -- tick 3
    step(sync)  -- tick 4: slow due
    assert_eq(sync.replicas.bob.e1.skills[2].level, 99,
              "broadcast observer catches up when its bucket is due")
end)

case("deep_leaf_write_produces_minimal_delta", function()
    local sync, e1 = build_world()
    step(sync)  -- tick 1: snapshots
    e1:set_leaf("skills", 2, "level", 42)
    -- skills is the slow bucket (period 4); flush through tick 4 before
    -- counting what a single leaf write produces
    step(sync)  -- tick 2
    step(sync)  -- tick 3
    sync:tick() -- tick 4: slow bucket due
    local counts = sync:deliver("bob")
    assert_eq(counts.reliable, 1, "exactly one frame for one leaf write")
    assert_eq(sync.replicas.bob.e1.skills[2].level, 42, "touched leaf updated")
    assert_eq(sync.replicas.bob.e1.skills[2].id, 2, "sibling field untouched")
    assert_eq(sync.replicas.bob.e1.skills[1].level, 1, "other slot untouched")
    assert_eq(sync.replicas.bob.e1.hp, 100, "other props untouched")
end)

case("resize_travels_whole_and_replica_parity", function()
    local sync, e1 = build_world()
    step(sync)  -- tick 1
    e1:resize("skills", 4)
    e1:set_leaf("skills", 4, "id", 7)
    for _ = 1, 3 do
        step(sync)  -- ticks 2..4: slow bucket due on tick 4
    end
    local bob = sync.replicas.bob.e1
    assert_eq(#bob.skills, 4, "replica grown to 4 slots")
    assert_eq(bob.skills[4].id, 7, "new slot leaf applied")
    assert_eq(bob.skills[1].id, 1, "old slots intact")
    e1:resize("skills", 1)
    for _ = 1, 4 do
        step(sync)  -- ticks 5..8: slow bucket due on tick 8
    end
    assert_eq(#sync.replicas.bob.e1.skills, 1, "replica shrunk to 1 slot")
    assert_true(deep_equal(sync.replicas.bob.e1.skills,
                           e1:get("skills")), "structured replica parity")
end)

case("persistence_channel_separated_from_sync", function()
    local sync = PS.new_sync(PS.define_schema(SCHEMA_SPEC))
    local e1 = sync:add_entity(PS.new_entity(sync, "e1", nil, {
        hp = 1, gold = 1, dbnote = "d", secret = "s",
        skills = { { id = 1, level = 1 } },
    }))
    -- no observers at all: persistence still journals persistent writes
    e1:set("hp", 5)                  -- not persistent
    e1:set("gold", 20)               -- persistent
    e1:set_leaf("skills", 1, "id", 9)  -- not persistent
    e1:resize("skills", 2)           -- not persistent
    e1:set("dbnote", "j1")           -- persistent
    local journal = sync:drain_persistence()
    assert_eq(#journal, 2, "only persistent props journaled")
    assert_eq(journal[1].path[1], "gold", "journal preserves write order (1)")
    assert_eq(journal[1].value, 20, "journal carries written value")
    assert_eq(journal[2].path[1], "dbnote", "journal preserves write order (2)")
    local again = sync:drain_persistence()
    assert_eq(#again, 0, "drain clears the journal")
    -- leaf/whole persistent path shapes
    e1:set_leaf("skills", 1, "level", 3)
    assert_eq(#sync:drain_persistence(), 0, "structured prop not persistent")
end)

case("detach_stops_delivery_and_reattach_resnaps", function()
    local sync, e1 = build_world()
    step(sync)
    sync:drop("bob", "e1")
    e1:set("hp", 55)
    step(sync)
    assert_true(sync.replicas.bob.e1 == nil, "dropped observer has no replica")
    sync:observe("bob", "other_client", "e1")
    step(sync)
    assert_eq(sync.replicas.bob.e1.hp, 55, "reattach resnapshots current state")
    e1:set("hp", 66)
    step(sync)
    assert_eq(sync.replicas.bob.e1.hp, 66, "post-reattach deltas flow again")
end)

case("same_tick_writes_coalesce_to_final_value", function()
    local sync, e1 = build_world()
    step(sync)
    e1:set("hp", 1)
    e1:set("hp", 2)
    e1:set("hp", 3)
    sync:tick()
    local counts = sync:deliver("bob")
    assert_eq(counts.reliable, 1, "one frame per path per flush window")
    assert_eq(sync.replicas.bob.e1.hp, 3, "final value wins")
end)

case("deliver_is_idempotent_after_drain", function()
    local sync, e1 = build_world()
    step(sync)
    e1:set("hp", 31)
    sync:tick()
    local first = sync:deliver("bob")
    assert_eq(first.reliable, 1, "first delivery applies the frame")
    assert_eq(sync.replicas.bob.e1.hp, 31, "replica updated once")
    local second = sync:deliver("bob")
    assert_eq(second.reliable, 0, "second delivery applies nothing")
    assert_eq(second.unreliable, 0, "no unreliable residue")
    assert_eq(sync.replicas.bob.e1.hp, 31, "replica unchanged by empty delivery")
end)

case("converged_replicas_equal_authoritative_views", function()
    local sync, e1 = build_world()
    step(sync)
    -- a deterministic burst across classes, channels and depths
    e1:set("hp", 9)
    e1:set("pos", 8)
    e1:set("gold", 7)
    e1:set("title", "ace")
    e1:set("dbnote", "n2")
    e1:set("secret", "s2")
    e1:set_leaf("skills", 2, "level", 6)
    e1:resize("skills", 3)
    e1:set_leaf("skills", 3, "id", 12)
    for _ = 1, 6 do
        step(sync)  -- enough ticks for every bucket (slow period 4) to fire
    end
    for _, obs in ipairs({ "alice", "bob", "basesrv" }) do
        local class = sync.observations[obs].e1
        local view = PS.authoritative_view(sync.schema, e1, class)
        assert_view_equal(view, sync.replicas[obs].e1,
                          "convergence for " .. obs)
    end
end)


case("metatable_intercept_matches_explicit_api", function()
    local sync, e1 = build_world()
    step(sync)
    e1.props.hp = 55                     -- intercepted scalar write
    e1.props.gold = 42                   -- intercepted persistent write
    e1.props.skills[2].level = 99        -- intercepted deep leaf write
    step(sync)
    step(sync)
    step(sync)  -- tick 4: slow bucket due for the leaf
    assert_eq(e1:get("hp"), 55, "intercept writes authoritative scalar")
    assert_eq(sync.replicas.bob.e1.hp, 55, "intercept scalar reaches replica")
    assert_eq(sync.replicas.alice.e1.gold, 42, "intercept persistent reaches owner")
    assert_eq(sync.replicas.bob.e1.skills[2].level, 99,
              "intercept leaf reaches broadcast replica")
    -- only gold is persistent in the shared schema (skills is not): the
    -- intercepted write journals exactly like set() would
    local journal = sync:drain_persistence()
    assert_eq(#journal, 1, "intercept writes journal through same pipeline")
    assert_eq(journal[1].path[1], "gold", "intercept journal keeps write order")
end)

case("metatable_intercept_rejects_length_write", function()
    local sync, e1 = build_world()
    assert_error("property_sync: length changes must go through",
                 function() e1.props.skills[3] = { id = 3, level = 3 } end,
                 "array length writes stay explicit (documented language limit)")
    assert_error("property_sync: undeclared property",
                 function() e1.props.unknown = 7 end,
                 "intercept respects the schema")
    assert_eq(#e1:get("skills"), 2, "rejected writes leave state untouched")
end)

print(string.format("property_sync_tests: %d cases passed", g_pass))
if g_pass < 12 then
    error("property_sync_tests: expected at least 12 cases, ran " .. g_pass)
end
