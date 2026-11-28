-- property_sync.lua — BigWorld-style entity property sync, pure Lua (5.4+ / 5.5 verified).
--
-- Dispatch APOLLO-LUASYNC-001 (2026-11-28): implement the BigWorld property
-- sync scheme (lib/entitydef data_description / property_owner / property_change,
-- server/cellapp witness) as a self-contained Lua module so its semantics can
-- be tested and judged on its own merits before any host-side adoption.
--
-- Implemented semantics (the dispatch checklist):
--   1. Visibility classes per property: CELL_PUBLIC / BASE_PUBLIC /
--      OWN_CLIENT / OTHER_CLIENT (+ PRIVATE as the negative case).
--   2. Owned-client direct path: the client that owns an entity receives its
--      visible changes on the next tick (low latency, bucket-independent);
--      all other observers receive changes through the throttled broadcast
--      path (per-property bucket period).
--   3. Reliable vs unreliable per property: reliable frames queue FIFO with
--      a per-observer gap-checked sequence; unreliable frames coalesce to
--      the latest value per path (volatile semantics) before delivery.
--   4. Per-property frequency buckets: each bucket flushes every N ticks;
--      dirty properties wait for their bucket.
--   5. Snapshot + incremental: a freshly attached observer receives a full
--      projected snapshot on the next tick, then deltas only.
--   6. Persistent properties: writes journal into a separate persistence
--      sink immediately (independent of observers, buckets and visibility).
--
-- Deliberate simplifications (documented, no invented semantics):
--   - One property change is represented as path + value, mirroring BigWorld
--     PropertyChange: path = {prop} for scalar/whole-prop writes,
--     {prop, slot, field} for deep leaf writes. No bit-level wire packing —
--     this module stops at the frame boundary on purpose.
--   - "Delivery" applies frames into a local replica table per observer;
--     network loss is out of scope (reliable ordering is still verified by
--     the per-observer sequence gap check).
--   - Visibility matrix: own sees CELL_PUBLIC+OWN_CLIENT; other clients see
--     CELL_PUBLIC+OTHER_CLIENT; base sees BASE_PUBLIC; PRIVATE stays
--     authoritative-only. Persistence is unfiltered (authoritative side).
--   - Within one deliver pass, reliable frames apply FIFO first, then the
--     latest unreliable frames by path key. Cross-class ordering is not a
--     contract; convergence is.

local PS = {}

-- ---------------------------------------------------------------- schema

local VISIBILITY = {
    cell_public  = true,
    base_public  = true,
    own_client   = true,
    other_client = true,
    private      = true,
}

local DEFAULT_BUCKET = "normal"

-- Observer classes. An observer binds per entity with a class derived from
-- its declared kind; own_client is only legal for the owning client.
local CLASSES = { own = true, other = true, base = true }

-- Flush period for a (class, prop) pair: the owning client bypasses buckets
-- (BigWorld owned-client direct path, 1-tick latency); broadcast classes
-- follow the prop's bucket period.
local function effective_period(class, meta)
    if class == "own" then
        return 1
    end
    return meta.period
end

local function fail(msg)
    error("property_sync: " .. msg, 0)
end

-- Validate a schema spec and freeze it into the internal representation.
-- spec = { buckets = {name = {period=N}}, props = {name = meta} }
-- meta = { visibility=..., bucket=..., reliable=bool, persistent=bool,
--          layout={field,...} (structured props only) }
function PS.define_schema(spec)
    spec = spec or {}
    local buckets = {}
    for name, b in pairs(spec.buckets or {}) do
        if type(name) ~= "string" or type(b.period) ~= "number" or
           b.period < 1 or math.floor(b.period) ~= b.period then
            fail("bucket '" .. tostring(name) .. "' needs integer period >= 1")
        end
        buckets[name] = b.period
    end
    if not buckets[DEFAULT_BUCKET] then
        buckets[DEFAULT_BUCKET] = 1
    end

    local order = {}
    local props = {}
    for name, meta in pairs(spec.props or {}) do
        if type(name) ~= "string" then
            fail("property name must be a string")
        end
        if not VISIBILITY[meta.visibility] then
            fail("property '" .. name .. "' has unknown visibility '" ..
                 tostring(meta.visibility) .. "'")
        end
        local bucket = meta.bucket or DEFAULT_BUCKET
        if not buckets[bucket] then
            fail("property '" .. name .. "' references undeclared bucket '" ..
                 bucket .. "'")
        end
        local layout = meta.layout
        if layout ~= nil then
            if type(layout) ~= "table" or #layout == 0 then
                fail("property '" .. name .. "' layout must be a non-empty array")
            end
            local fields = {}
            for _, field in ipairs(layout) do
                if type(field) ~= "string" then
                    fail("property '" .. name .. "' layout fields must be strings")
                end
                if fields[field] then
                    fail("property '" .. name .. "' has duplicate field '" ..
                         field .. "'")
                end
                fields[field] = true
            end
        end
        props[name] = {
            visibility = meta.visibility,
            bucket = bucket,
            period = buckets[bucket],
            reliable = meta.reliable == true,
            persistent = meta.persistent == true,
            layout = layout,  -- nil for scalar props
        }
        order[#order + 1] = name
    end
    table.sort(order)  -- deterministic declaration order for frames/snapshots
    return { props = props, order = order, buckets = buckets }
end

local function schema_prop(schema, name)
    local meta = schema.props[name]
    if not meta then
        fail("undeclared property '" .. tostring(name) .. "'")
    end
    return meta
end

-- ---------------------------------------------------------------- copying

-- Deep copy for structured prop values: arrays of field tables (the value
-- shapes this module produces; cycles impossible by construction). Scalars
-- pass through.
local function copy_value(schema, name, value)
    local meta = schema_prop(schema, name)
    if not meta.layout then
        return value
    end
    local out = {}
    for i, slot in ipairs(value) do
        local row = {}
        for _, field in ipairs(meta.layout) do
            row[field] = slot[field]
        end
        out[i] = row
    end
    return out
end

-- path key for per-path bookkeeping (dirty marks, sent marks, mailbox slots)
local function path_key(path)
    return table.concat(path, "\1")
end

-- Transparent write face (the dispatch's "accessor metatable intercepts
-- writes -> diff queue" face): ent.props.hp = 100 behaves exactly like
-- ent:set("hp", 100); ent.props.skills[2].level = 99 behaves like
-- ent:set_leaf("skills", 2, "level", 99). Every intercepted write routes
-- through the same mark_dirty/persist pipeline, so frames, watermarks and
-- the journal are identical to the explicit API.
--
-- Language limits (honest, not hidden): array length changes are not
-- interceptable (`#` is read-only and `t[n] = x` on a fresh index is a
-- __newindex, not a length write) — resize() stays explicit for that.
local function make_row_proxy(sync, ent, name, slot)
    local mt = {}
    mt.__index = ent._state[name][slot]
    mt.__newindex = function(_, field, value)
        ent:set_leaf(name, slot, field, value)
    end
    return setmetatable({}, mt)
end

local function make_array_proxy(sync, ent, name)
    local rows = ent._state[name]
    local mt = {}
    mt.__len = function()
        return rows and #rows or 0
    end
    mt.__index = function(_, slot)
        local i = tonumber(slot)
        if not i or i < 1 or not rows or i > #rows then
            return nil
        end
        return make_row_proxy(sync, ent, name, i)
    end
    mt.__newindex = function(_, slot)
        fail("length changes must go through ent:resize('" .. name .. "', n); " ..
             "indexed assignment on the array proxy is not a length write")
    end
    return setmetatable({}, mt)
end

local function make_props(sync, ent)
    local mt = {}
    mt.__index = function(_, name)
        local meta = schema_prop(sync.schema, name)
        if meta.layout then
            return make_array_proxy(sync, ent, name)
        end
        return ent._state[name]
    end
    mt.__newindex = function(_, name, value)
        ent:set(name, value)
    end
    return setmetatable({}, mt)
end

-- ---------------------------------------------------------------- entity

local Entity = {}
Entity.__index = Entity

-- Create an entity bound to a sync driver.
--   id    unique entity id
--   owner client id that owns this entity (or nil — nobody sees OWN_CLIENT)
--   init  optional {prop = value} initial authoritative state
function PS.new_entity(sync, id, owner, init)
    local ent = {
        id = id,
        owner = owner,
        _sync = sync,
        _state = {},       -- prop -> scalar value or array of field tables
        _dirty = {},       -- path_key -> write sequence at last write
        _leaf = {},        -- path_key -> {name, slot, field} for leaf writes
        _sent = {},        -- class -> { path_key -> flushed-as-of write seq }
    }
    for k in pairs(CLASSES) do
        ent._sent[k] = {}
    end
    if init then
        for name, value in pairs(init) do
            schema_prop(sync.schema, name)
            ent._state[name] = copy_value(sync.schema, name, value)
        end
    end
    -- Intercepting write face; built after init so proxies see final state.
    ent.props = make_props(sync, ent)
    return setmetatable(ent, Entity)
end

local function write_seq(sync)
    sync.write_seq = sync.write_seq + 1
    return sync.write_seq
end

-- Persist a written value into the journal (persistent props only). Leaf and
-- scalar writes journal the scalar as-is; whole-prop writes deep-copy the
-- structured skeleton. The journal records what was written, in write order.
local function persist(sync, ent, path, value, deep)
    local meta = schema_prop(sync.schema, path[1])
    if not meta.persistent then
        return
    end
    sync.persistence_n = sync.persistence_n + 1
    sync.persistence[sync.persistence_n] = {
        entity = ent.id,
        path = { table.unpack(path) },
        value = deep and copy_value(sync.schema, path[1], value) or value,
        seq = sync.persistence_n,
    }
end

local function mark_dirty(sync, ent, path, leaf)
    local key = path_key(path)
    ent._dirty[key] = write_seq(sync)
    ent._leaf[key] = leaf
end

-- Scalar (whole-prop) write. Authoritative state updates immediately;
-- observers converge on the next flush that covers this property.
function Entity:set(name, value)
    local meta = schema_prop(self._sync.schema, name)
    if meta.layout then
        fail("property '" .. name .. "' is structured; use set_leaf/resize")
    end
    if value == nil then
        fail("property values are typed and non-nil; got nil for '" ..
             name .. "'")
    end
    self._state[name] = value
    mark_dirty(self._sync, self, { name }, nil)
    persist(self._sync, self, { name }, value, false)
end

-- Deep leaf write (BigWorld path semantics: only the touched leaf dirties).
function Entity:set_leaf(name, slot, field, value)
    local meta = schema_prop(self._sync.schema, name)
    if not meta.layout then
        fail("property '" .. name .. "' is scalar; use set")
    end
    local rows = self._state[name]
    if type(slot) ~= "number" or slot < 1 or slot > #rows or
       math.floor(slot) ~= slot then
        fail("slot out of range for '" .. name .. "': " .. tostring(slot))
    end
    local known
    for _, f in ipairs(meta.layout) do
        if f == field then
            known = true
            break
        end
    end
    if not known then
        fail("undeclared field '" .. tostring(field) .. "' on '" .. name .. "'")
    end
    if value == nil then
        fail("property values are typed and non-nil")
    end
    rows[slot][field] = value
    mark_dirty(self._sync, self,
               { name, slot, field }, { name = name, slot = slot, field = field })
    persist(self._sync, self, { name, slot, field }, value, false)
end

-- Length change: grow appends empty slot skeletons, shrink truncates. The
-- whole prop travels as one frame (honest full-prop degradation for length
-- changes).
function Entity:resize(name, n)
    local meta = schema_prop(self._sync.schema, name)
    if not meta.layout then
        fail("property '" .. name .. "' is scalar; resize is structured-only")
    end
    if type(n) ~= "number" or n < 0 or math.floor(n) ~= n then
        fail("resize needs integer n >= 0, got " .. tostring(n))
    end
    local rows = self._state[name]
    local old = #rows
    for i = old + 1, n do
        rows[i] = {}
    end
    for i = n + 1, old do
        rows[i] = nil
    end
    mark_dirty(self._sync, self, { name }, nil)
    persist(self._sync, self, { name }, rows, true)
end

-- Authoritative read (the test oracle reads through this).
function Entity:get(name)
    schema_prop(self._sync.schema, name)
    return self._state[name]
end

-- ------------------------------------------------------------- visibility

-- Does observer class `class` see a property with visibility `vis`?
local function visible(class, vis)
    if vis == "cell_public" then
        return class == "own" or class == "other"
    elseif vis == "own_client" then
        return class == "own"
    elseif vis == "other_client" then
        return class == "other"
    elseif vis == "base_public" then
        return class == "base"
    end
    return false  -- private: authoritative only
end

-- Projected authoritative view for one (entity, class) — the consistency
-- oracle. Structured props travel as slot skeletons with current values.
function PS.authoritative_view(schema, ent, class)
    local view = {}
    for _, name in ipairs(schema.order) do
        local meta = schema.props[name]
        if visible(class, meta.visibility) then
            view[name] = copy_value(schema, name, ent._state[name])
        end
    end
    return view
end

-- ---------------------------------------------------------------- sync

local Sync = {}
Sync.__index = Sync

function PS.new_sync(schema)
    return setmetatable({
        schema = schema,
        now = 0,
        write_seq = 0,
        entities = {},        -- id -> entity
        observations = {},    -- observer_id -> { entity_id -> class }
        attached = {},        -- observer_id -> { entity_id -> bool }
        pending_attach = {},  -- array of {observer=..., entity=...}
        mailboxes = {},       -- observer_id -> {reliable={...},unreliable={...},seq=N}
        replicas = {},        -- observer_id -> { entity_id -> projected view }
        replica_seq = {},     -- observer_id -> last applied reliable seq
        persistence = {},     -- array of journal entries
        persistence_n = 0,
    }, Sync)
end

function Sync:add_entity(ent)
    if self.entities[ent.id] then
        fail("duplicate entity id " .. tostring(ent.id))
    end
    self.entities[ent.id] = ent
    return ent
end

-- kind: "own_client" (must equal entity owner), "other_client", "base".
function Sync:observe(observer_id, kind, entity_id)
    local ent = self.entities[entity_id]
    if not ent then
        fail("observe of unknown entity " .. tostring(entity_id))
    end
    local class
    if kind == "own_client" then
        if ent.owner ~= observer_id then
            fail("own_client observation requires the owning client")
        end
        class = "own"
    elseif kind == "other_client" then
        class = "other"
    elseif kind == "base" then
        class = "base"
    else
        fail("unknown observer kind '" .. tostring(kind) .. "'")
    end
    local obs = self.observations[observer_id]
    if not obs then
        obs = {}
        self.observations[observer_id] = obs
        self.mailboxes[observer_id] = { reliable = {}, unreliable = {}, seq = 0 }
        self.replicas[observer_id] = {}
        self.attached[observer_id] = {}
    end
    if not obs[entity_id] then
        obs[entity_id] = class
        self.pending_attach[#self.pending_attach + 1] =
            { observer = observer_id, entity = entity_id }
    end
end

function Sync:drop(observer_id, entity_id)
    local obs = self.observations[observer_id]
    if obs and obs[entity_id] then
        obs[entity_id] = nil
        self.attached[observer_id][entity_id] = nil
        self.replicas[observer_id][entity_id] = nil
    end
end

-- Push one frame into one observer's mailbox. Reliable frames get a
-- per-observer sequence (frames are copied so per-box state stays local);
-- unreliable frames coalesce per path (volatile, latest wins).
local function mailbox_push(sync, observer_id, frame, meta)
    local box = sync.mailboxes[observer_id]
    if meta.reliable then
        box.seq = box.seq + 1
        local copy = {
            entity = frame.entity,
            kind = frame.kind,
            path = frame.path,
            slot = frame.slot,
            field = frame.field,
            value = frame.value,
            seq = box.seq,
        }
        box.reliable[#box.reliable + 1] = copy
    else
        box.unreliable[frame.entity .. "\1" .. path_key(frame.path)] = {
            entity = frame.entity,
            kind = frame.kind,
            path = frame.path,
            slot = frame.slot,
            field = frame.field,
            value = frame.value,
        }
    end
end

-- Is bucket period `period` due on tick `now` (ticks count from 1)?
local function due(now, period)
    return now % period == 0
end

-- Flush one (entity, class) window: emit frames for dirty paths the class
-- can see whose bucket is due, in ascending write order, to every attached
-- observer of that class. Advances the class watermark for emitted paths
-- (and for all dirty paths when nobody of this class listens — a late
-- attach reconstructs from snapshot, never from stale deltas).
local function flush_class(sync, ent, class)
    local sent = ent._sent[class]
    local pending = {}
    for key, dirty_seq in pairs(ent._dirty) do
        if dirty_seq > (sent[key] or 0) then
            pending[#pending + 1] = key
        end
    end
    if #pending == 0 then
        return
    end

    local observers = {}
    for observer_id, obs in pairs(sync.observations) do
        if obs[ent.id] == class and sync.attached[observer_id][ent.id] then
            observers[#observers + 1] = observer_id
        end
    end

    -- deterministic flush order: ascending dirty write sequence
    table.sort(pending, function(a, b)
        return ent._dirty[a] < ent._dirty[b]
    end)

    if #observers == 0 then
        for _, key in ipairs(pending) do
            sent[key] = ent._dirty[key]
        end
        return
    end

    for _, key in ipairs(pending) do
        local leaf = ent._leaf[key]
        local name = leaf and leaf.name or string.gsub(key, "\1.*$", "")
        local meta = schema_prop(sync.schema, name)
        -- A shrink supersedes pending leaf deltas for removed slots: the
        -- resize's whole-prop frame (dirty at its own seq) carries the
        -- truth, so drop the stale leaf and advance its watermark.
        if leaf and ent._state[name][leaf.slot] == nil then
            sent[key] = ent._dirty[key]
        elseif visible(class, meta.visibility) and
               due(sync.now, effective_period(class, meta)) then
            local frame = {
                entity = ent.id,
                path = leaf and { leaf.name, leaf.slot, leaf.field } or
                       { name },
            }
            if leaf then
                frame.kind = "leaf"
                frame.slot = leaf.slot
                frame.field = leaf.field
                frame.value = ent._state[leaf.name][leaf.slot][leaf.field]
            elseif meta.layout then
                frame.kind = "whole"
                frame.value = copy_value(sync.schema, name, ent._state[name])
            else
                frame.kind = "scalar"
                frame.value = ent._state[name]
            end
            for _, observer_id in ipairs(observers) do
                mailbox_push(sync, observer_id, frame, meta)
            end
            sent[key] = ent._dirty[key]
        end
    end
end

-- One simulation tick: snapshots for fresh observers, then flushes per
-- entity per class (own first — the direct path leads broadcast by design).
function Sync:tick()
    self.now = self.now + 1

    -- 1. snapshot pending observers: full projected state now; watermark
    --    advanced to current marks so pre-attach writes never re-arrive.
    while #self.pending_attach > 0 do
        local job = table.remove(self.pending_attach, 1)
        local ent = self.entities[job.entity]
        local class = self.observations[job.observer][job.entity]
        self.replicas[job.observer][job.entity] =
            PS.authoritative_view(self.schema, ent, class)
        self.attached[job.observer][job.entity] = true
        local sent = ent._sent[class]
        for key, seq in pairs(ent._dirty) do
            if seq > (sent[key] or 0) then
                sent[key] = seq
            end
        end
    end

    -- 2. flush every entity per class (deterministic id order via pairs is
    --    not required: frames carry entity ids and replica apply is keyed).
    for _, ent in pairs(self.entities) do
        flush_class(self, ent, "own")
        flush_class(self, ent, "other")
        flush_class(self, ent, "base")
    end
end

-- Deliver one observer's mailbox into its replicas. Reliable frames apply
-- FIFO with a per-observer gap check; unreliable frames apply latest per
-- path. Returns { reliable = n, unreliable = m }.
function Sync:deliver(observer_id)
    local box = self.mailboxes[observer_id]
    if not box then
        fail("unknown observer '" .. tostring(observer_id) .. "'")
    end
    local applied = { reliable = 0, unreliable = 0 }

    local last_seq = self.replica_seq[observer_id] or 0
    for _, frame in ipairs(box.reliable) do
        if frame.seq ~= last_seq + 1 then
            fail("reliable sequence gap for observer '" ..
                 tostring(observer_id) .. "': expected " .. (last_seq + 1) ..
                 ", got " .. tostring(frame.seq))
        end
        last_seq = frame.seq
        self:apply_frame(observer_id, frame)
        applied.reliable = applied.reliable + 1
    end
    box.reliable = {}
    self.replica_seq[observer_id] = last_seq

    local keys = {}
    for key in pairs(box.unreliable) do
        keys[#keys + 1] = key
    end
    table.sort(keys)
    for _, key in ipairs(keys) do
        self:apply_frame(observer_id, box.unreliable[key])
        applied.unreliable = applied.unreliable + 1
    end
    box.unreliable = {}
    return applied
end

-- Apply one frame into the observer's replica for the frame's entity.
function Sync:apply_frame(observer_id, frame)
    local replica = self.replicas[observer_id][frame.entity]
    if replica == nil then
        return  -- frame raced with a drop; the drop wins
    end
    local path = frame.path
    if frame.kind == "leaf" then
        local rows = replica[path[1]]
        if rows == nil then
            fail("leaf frame for invisible prop '" .. path[1] .. "'")
        end
        local row = rows[path[2]]
        if row == nil then
            row = {}
            rows[path[2]] = row
        end
        row[path[3]] = frame.value
    else  -- "scalar" and "whole" both assign at the root of the prop
        replica[path[1]] = frame.value
    end
end

-- Drain and clear the persistence journal (separate channel; independent of
-- observers, buckets and visibility).
function Sync:drain_persistence()
    local out = self.persistence
    self.persistence = {}
    self.persistence_n = 0
    return out
end

return PS
