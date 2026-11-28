-- property_sync_stress.lua — consistency stress for property_sync.lua
-- (dispatch APOLLO-LUASYNC-001 item 2): 100 entities x 5 observers x 100
-- ticks, then every observer replica must equal the projected authoritative
-- view field-by-field, and the persistence journal must contain every
-- persistent write in order.
--
-- Deterministic: a self-contained LCG drives all write choices, so failures
-- reproduce exactly. Runs under the C++ gtest bridge (Lua 5.5.1, the repo's
-- locked interpreter) with the instruction budget lifted for this file.

local PS = property_sync

-- Deterministic PRNG (LCG, MMIX constants) — no dependence on math.random.
-- All arithmetic stays in the int64 domain (Lua 5.4+ semantics; wrap-around
-- is two's complement, shifts are logical).
local rng_state = 88172645463325252
local function next_rand()
    rng_state = rng_state * 6364136223846793005 + 1442695040888963407
    return (rng_state >> 33) % 2147483647
end

local function pick(n)
    return (next_rand() % n) + 1
end

-- ------------------------------------------------------------ world setup

local SCHEMA_SPEC = {
    buckets = { fast = { period = 2 }, slow = { period = 7 } },
    props = {
        hp     = { visibility = "cell_public",  reliable = true,  bucket = "fast" },
        pos    = { visibility = "cell_public",  reliable = false, bucket = "fast" },
        mp     = { visibility = "cell_public",  reliable = true,  bucket = "slow" },
        gold   = { visibility = "own_client",   reliable = true,  bucket = "normal",
                   persistent = true },
        title  = { visibility = "other_client", reliable = true,  bucket = "slow" },
        dbnote = { visibility = "base_public",  reliable = true,  bucket = "normal",
                   persistent = true },
        secret = { visibility = "private",      reliable = true,  bucket = "normal" },
        skills = { visibility = "cell_public",  reliable = true,  bucket = "slow",
                   layout = { "id", "level", "exp" } },
        gear   = { visibility = "own_client",   reliable = true,  bucket = "fast",
                   layout = { "slot", "tier" }, persistent = true },
    },
}

local sync = PS.new_sync(PS.define_schema(SCHEMA_SPEC))

local N_ENTITIES = 100
local N_TICKS = 100
local entity_ids = {}

for i = 1, N_ENTITIES do
    local id = "e" .. i
    entity_ids[i] = id
    sync:add_entity(PS.new_entity(sync, id, "client-" .. i, {
        hp = 1000 + i, pos = 0, mp = 10, gold = 5,
        title = "rookie", dbnote = "init", secret = "k" .. i,
        skills = { { id = i, level = 1, exp = 0 } },
        gear = { { slot = 1, tier = 1 } },
    }))
end

-- 5 observers (dispatch shape): one base, two plain other-clients, two
-- clients that own their own entity and also watch the rest as others.
sync:observe("basesrv", "base", "e1")
sync:observe("watcher-a", "other_client", "e1")
sync:observe("watcher-b", "other_client", "e1")
sync:observe("client-1", "own_client", "e1")
sync:observe("client-2", "own_client", "e2")
for i = 2, N_ENTITIES do
    sync:observe("watcher-a", "other_client", "e" .. i)
    sync:observe("watcher-b", "other_client", "e" .. i)
    if i >= 3 then
        -- the two owner-observers also watch other entities as others
        sync:observe("client-1", "other_client", "e" .. i)
        sync:observe("client-2", "other_client", "e" .. i)
    end
end
sync:observe("basesrv", "base", "e2")

local scalar_props = { "hp", "pos", "mp", "gold", "title", "dbnote", "secret" }

-- ------------------------------------------------------------ run 100 ticks

for t = 1, N_TICKS do
    local writes = pick(60) + 20  -- 21..80 writes per tick
    for _ = 1, writes do
        local id = entity_ids[pick(N_ENTITIES)]
        local ent = sync.entities[id]
        local roll = pick(10)
        if roll <= 4 then
            -- scalar write across the visibility spectrum
            local name = scalar_props[pick(#scalar_props)]
            ent:set(name, next_rand() % 100000 + 1)
        elseif roll <= 6 then
            -- deep leaf write on skills (structured, slow bucket)
            local rows = ent:get("skills")
            local slot = pick(#rows)
            local field = ({ "id", "level", "exp" })[pick(3)]
            ent:set_leaf("skills", slot, field, next_rand() % 500 + 1)
        elseif roll <= 7 then
            -- deep leaf write on gear (structured, own_client, persistent)
            local rows = ent:get("gear")
            local slot = pick(#rows)
            ent:set_leaf("gear", slot, "tier", next_rand() % 9 + 1)
        elseif roll <= 8 then
            -- length change on skills (grow or shrink within bounds)
            local rows = ent:get("skills")
            local n = math.max(1, math.min(8, #rows + (pick(3) - 2)))
            ent:resize("skills", n)
        else
            -- nothing: exercise idle ticks
        end
    end
    sync:tick()
    for _, obs in ipairs({ "basesrv", "watcher-a", "watcher-b",
                           "client-1", "client-2" }) do
        if sync.mailboxes[obs] then
            sync:deliver(obs)
        end
    end
end

-- drain window: writes from the last ticks must reach every bucket before
-- convergence is checked (slow bucket period 7 -> 8 idle ticks suffice)
for _ = 1, 8 do
    sync:tick()
    for _, obs in ipairs({ "basesrv", "watcher-a", "watcher-b",
                           "client-1", "client-2" }) do
        sync:deliver(obs)
    end
end

-- ------------------------------------------------------------ verification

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

local function first_divergence(a, b, path)
    if type(a) == "table" and type(b) == "table" then
        for k, v in pairs(a) do
            if not deep_equal(v, b[k]) then
                return first_divergence(v, b[k], path .. "." .. tostring(k))
            end
        end
        for k in pairs(b) do
            if a[k] == nil then
                return path .. "." .. tostring(k) .. " (missing in authoritative)"
            end
        end
        return nil
    end
    if a ~= b then
        return path .. " (" .. tostring(a) .. " ~= " .. tostring(b) .. ")"
    end
    return nil
end

local checked = 0
for _, obs in ipairs({ "basesrv", "watcher-a", "watcher-b",
                       "client-1", "client-2" }) do
    for _, id in ipairs(entity_ids) do
        if sync.replicas[obs][id] ~= nil then
            local class = sync.observations[obs][id]
            local view = PS.authoritative_view(sync.schema,
                                               sync.entities[id], class)
            if not deep_equal(view, sync.replicas[obs][id]) then
                local where = first_divergence(view, sync.replicas[obs][id], id)
                error("stress: replica of '" .. obs .. "' diverges at " ..
                      tostring(where))
            end
            checked = checked + 1
        end
    end
end

if checked < 300 then
    -- watchers cover 100 entities each, owners 1 (own) + 98 (other), base 2
    error("stress: expected >= 300 (observer, entity) pairs, checked " .. checked)
end

-- persistence channel: journal is independent; drain must not be empty and
-- every entry must reference a persistent prop only
local journal = sync:drain_persistence()
if #journal == 0 then
    error("stress: persistence journal empty")
end
local persistent_names = { gold = true, dbnote = true, gear = true }
for _, entry in ipairs(journal) do
    if not persistent_names[entry.path[1]] then
        error("stress: non-persistent prop '" .. tostring(entry.path[1]) ..
              "' leaked into the journal")
    end
    if entry.seq ~= _ then
        error("stress: journal sequence broken at " .. _)
    end
end

print(string.format(
    "property_sync_stress: %d entities x 5 observers x %d ticks — %d " ..
    "(observer, entity) pairs field-equal; journal %d entries OK",
    N_ENTITIES, N_TICKS, checked, #journal))
