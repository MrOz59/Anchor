"""Build hold and release orders for one to three campaign companions, each on its own numpad key."""
import hashlib
import json
from pathlib import Path
import struct
import tempfile

from .ebx_edit import Asset, Editor
from .game import CONFIG, FOLLOWER, GROUPS, OBJECTIVES, SPAWNER, SP_LEVEL, TACTICS, game_info, load_assets
from .vendor.offlinekeep.ebx import djb2_xor
from .vendor.offlinekeep.fbmod import build_fbmod

ACTIONS = ("hold", "release")
DEFAULT_PARTY = ("cassandra", "varric", "solas")
# The engine's table of input actions is full: it takes 78 entries and the game ships 77, so new
# actions cannot be registered. These six only serve multiplayer (callouts, voice, potion), which
# leaves them free in the campaign. Each one carries a single order.
SPARE = ("ConceptCallout0", "ConceptCallout1", "ConceptCallout2", "ConceptCallout3",
         "ConceptPushToTalk", "ConceptMPPotion1")
MOD_NAME = "Anchor.fbmod"
MANIFEST = "party.json"


def signed_hash(name):
    return struct.unpack("<i", struct.pack("<I", djb2_xor(name)))[0]


def ptr(index):
    return struct.pack("<I", index + 1)


def enum(asset, kind, name):
    cls = next(c for c in asset.classes if c["name"] == kind)
    return next(f["off"] for f in asset.fields[cls["fidx"]:cls["fidx"] + cls["fcount"]] if f["name"] == name)


def validate_party(members):
    if not 1 <= len(members) <= 3 or len(set(members)) != len(members) or set(members) - GROUPS.keys():
        raise ValueError("Escolha de um a três companheiros distintos: " + ", ".join(GROUPS))


def channels(members):
    validate_party(members)
    return [(member, action, 2 * seat + i + 1) for seat, member in enumerate(members) for i, action in enumerate(ACTIONS)]


def setup_inputs(concepts, mappings, seats):
    """Move each used spare action to its numpad key. Returns (edited concepts asset, {channel: action id})."""
    keys = Editor(concepts)
    key_template = next(iter(concepts.matching("KeyboardInputActionData")))
    actions = {}
    for _, _, channel in seats:
        concept = enum(concepts, "InputConceptIdentifiers", SPARE[channel - 1])
        key = enum(concepts, "InputDeviceKeys", f"IDK_Numpad{channel}")
        if any(o.get("Key") == key for o in concepts.objects):
            raise ValueError(f"Tecla em uso no canal {channel}")
        actions[channel] = mappings.one("EntryInputActionMappingData", ConceptIdentifier=concept)["ActionIdentifier"]
        kid = keys.clone(concepts, key_template, Key=key, IsAnalog=False, NegateValue=False)
        # Replacing the list also drops the gamepad buttons the multiplayer action was on.
        keys.replace_array(concepts.one("InputActionsData", ConceptIdentifier=concept), "InputActions", ptr(kid))
    return keys.encode(), actions


def event(src, out_id, dst, in_id, target_type):
    return struct.pack("<IIiii", src + 1, dst + 1, out_id, in_id, target_type)


def link(src, field, dst):
    return struct.pack("<IIii", src + 1, dst + 1, field, 0)


def wire_companion(actor, sp_level, objectives, spawner, hold_id, orders):
    """orders: [(order name, input action id)] for this companion."""
    graph = Editor(actor)
    blueprint = actor.objects[0]
    pawn = actor.objects[blueprint["Object"]["ref"]]
    if pawn["$type"] != "CreatureEntityData":
        raise ValueError("Blueprint de companheiro incompatível")
    # Ports and event target realms come from the shipped SP level and objective prefabs.
    input_node = next(o for o in sp_level.matching("PlayerInputTriggerEntityData")
                      if o["Realm"] == 0 and o["EnabledFromStart"] and o["SendTriggerEvents"] and o["HoldDownTime"] == 0)
    sync_node = actor.matching("EventSyncEntityData")[0]
    hold_node = spawner.one("BWSetObjectiveEntityData", Objective=hold_id)
    clear_node = objectives.one("BWClearObjectiveEntityData", Realm=1)
    hold_links = [c for c in spawner.objects[0]["LinkConnections"] if c["Source"] == {"ref": hold_node["$index"]}]
    waypoint_link = next(c for c in hold_links if spawner.objects[c["Target"]["ref"]]["$type"] == "ObjectiveWaypointData")
    character_link = next(c for c in hold_links if spawner.objects[c["Target"]["ref"]]["$type"] == "BWCharacterSpawnReferenceObjectData")
    clear_link = next(c for c in objectives.objects[0]["LinkConnections"] if c["Source"] == {"ref": clear_node["$index"]})
    set_event = next(c for c in spawner.objects[0]["EventConnections"] if c["Target"] == {"ref": hold_node["$index"]})
    clear_event = next(c for c in objectives.objects[0]["EventConnections"] if c["Target"] == {"ref": clear_node["$index"]})
    sync_input = next(c for c in blueprint["EventConnections"] if c["Target"] == {"ref": sync_node["$index"]} and c["TargetType"] == 2)
    for action, action_id in orders:
        trigger = graph.clone(sp_level, input_node, label=action + "-input", EntryInputActions=action_id)
        relay = graph.clone(actor, sync_node, label=action + "-sync")
        nodes = [trigger, relay]
        if action == "hold":
            target = graph.clone(spawner, hold_node, label="hold-objective")
            waypoint = graph.clone(spawner, spawner.objects[waypoint_link["Target"]["ref"]], label="hold-waypoint")
            nodes.append(waypoint)
            graph.extend_array(blueprint, "LinkConnections", link(target, waypoint_link["SourceFieldId"], waypoint))
            # Use the companion's world transform for its hold waypoint.
            transform = signed_hash("Transform")
            graph.extend_array(blueprint, "PropertyConnections",
                               struct.pack("<IIii?3x", pawn["$index"] + 1, waypoint + 1, transform, transform, False))
            char_port = character_link["SourceFieldId"]
            receiver = set_event
        else:
            target = graph.clone(objectives, clear_node, label="release-objective")
            char_port = clear_link["SourceFieldId"]
            receiver = clear_event
        graph.extend_array(pawn, "Components", b"".join(ptr(i) for i in nodes + [target]))
        graph.extend_array(blueprint, "LinkConnections", link(target, char_port, pawn["$index"]))
        graph.extend_array(blueprint, "EventConnections",
                           event(trigger, signed_hash("OnTrigger"), relay, sync_input["TargetEvent"]["Id"], 2) +
                           event(relay, signed_hash("Out"), target, receiver["TargetEvent"]["Id"], receiver["TargetType"]))
    return graph.encode()


def same_stock_objects(old, new, extended=(), replaced=()):
    """All stock scalar fields, GUIDs and connections must survive the edit.

    extended and replaced name the (object index, field) arrays that may grow or change.
    """
    decoded = Asset(new)
    if old.file_guid != decoded.file_guid or old.imports != decoded.imports:
        raise ValueError("GUID ou imports modificados")
    for original, edited in zip(old.objects, decoded.objects, strict=False):
        for field, value in original.items():
            other = edited[field]
            if (original["$index"], field) in replaced:
                continue
            if (original["$index"], field) in extended:
                if other[:len(value)] != value or len(other) <= len(value):
                    raise ValueError(f"Array original divergente: {field}")
            elif other != value:
                raise ValueError(f"Objeto original divergente: {original['$index']}.{field}")
    if len(decoded.objects) <= len(old.objects):
        raise ValueError("Nenhum nó novo")


def write_atomic(path, data):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as out:
        tmp = Path(out.name)
        try:
            out.write(data)
            out.flush()
            tmp.replace(path)
        finally:
            tmp.unlink(missing_ok=True)


def build(root, members, outdir):
    seats = channels(members)
    info = game_info(root)
    if info["patch"] != 11:
        raise ValueError(f"Este protótipo requer o patch 11. Detectado: {info['patch']}")
    a = load_assets(root, members)
    key_name = CONFIG + "playerinputconcepts"
    keys = a[key_name]
    data, actions = setup_inputs(keys, a[CONFIG + "playerinputmapping"], seats)
    edited = {key_name: data}
    same_stock_objects(keys, data, replaced={
        (keys.one("InputActionsData", ConceptIdentifier=enum(keys, "InputConceptIdentifiers", SPARE[channel - 1]))["$index"], "InputActions")
        for channel in actions})
    hold = a[TACTICS].objects[0]["HoldPositionObjective"]
    for name in members:
        resource = FOLLOWER + name
        actor = a[resource]
        edited[resource] = wire_companion(actor, a[SP_LEVEL], a[OBJECTIVES], a[SPAWNER], hold,
                                         [(action, actions[num]) for member, action, num in seats if member == name])
        same_stock_objects(actor, edited[resource], {(0, x) for x in ("EventConnections", "LinkConnections", "PropertyConnections")} |
                           {(actor.objects[0]["Object"]["ref"], "Components")})
    package = build_fbmod(list(edited.items()), info["head"], "Anchor: party orders",
                          category="Gameplay", version="0.1", description="Experimental companion hold and release inputs for " + ", ".join(members))
    outdir.mkdir(parents=True, exist_ok=True)
    manifest = {"version": 1, "game": info, "companions": list(members), "sha256": hashlib.sha256(package).hexdigest()}
    write_atomic(outdir / MOD_NAME, package)
    write_atomic(outdir / MANIFEST, (json.dumps(manifest, indent=2) + "\n").encode())
    return manifest
