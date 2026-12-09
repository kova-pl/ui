#!/usr/bin/env python3
"""Execute the Kova UI host-semantics v1 reference fixtures."""

from __future__ import annotations

import argparse
import base64
import bisect
import copy
import hashlib
import json
import math
import posixpath
import re
import sys
import zlib
from pathlib import Path


sys.dont_write_bytecode = True

ROOT = Path(__file__).resolve().parent
SCHEMA_DIR = ROOT / "schemas"
SCENARIO_DIR = ROOT / "fixtures" / "scenarios"
HOST_DIR = ROOT / "fixtures" / "hosts"

HOSTS = ("macos", "windows", "linux", "ios", "android")
ROLES = (
    "None", "Group", "Heading", "Text", "Button", "Link", "Image", "List",
    "ListItem", "Option", "TextBox", "Dialog", "Status", "Menu", "MenuItem",
    "TabList", "Tab", "TabPanel", "Tree", "TreeItem", "Table", "Row", "Cell",
    "ColumnHeader", "Separator",
)
STATES = (
    "disabled", "focused", "selected", "checked", "expanded", "busy",
    "required", "readonly", "invalid", "modal", "pressed", "live",
)
ACTIONS = (
    "focus", "press", "set_value", "dismiss", "expand", "collapse",
    "show_menu", "scroll_into_view",
)
FILE_ACTIONS = ("read", "write")
AUTHORITY_DOMAINS = ("fs", "net", "proc", "env")
NATIVE_UI_BOUNDARY = "native_ui"
COMMON_EVENTS = (
    "created", "shown", "activated", "deactivated", "resized", "moved",
    "close_requested", "close_cancelled", "closing", "destroyed",
)
FAMILY_EVENTS = {
    "desktop": ("minimized", "restored"),
    "mobile": ("backgrounded", "suspended", "foregrounded", "resumed", "state_restored"),
}
FAMILY_BY_HOST = {
    "macos": "desktop",
    "windows": "desktop",
    "linux": "desktop",
    "ios": "mobile",
    "android": "mobile",
}
TEXT_OFFSET_UNIT_BY_HOST = {
    "macos": "utf16",
    "windows": "utf16",
    "linux": "unicode_scalar",
    "ios": "utf16",
    "android": "utf16",
}
SCENARIOS = {
    "focus": ("focus.v1.json", "focus.v1.schema.json"),
    "accessibility": ("accessibility.v1.json", "accessibility.v1.schema.json"),
    "text-position": ("text-position.v1.json", "text-position.v1.schema.json"),
    "file-grants": ("file-grants.v1.json", "file-grant.v1.schema.json"),
    "window-lifecycle": ("window-lifecycle.v1.json", "window-lifecycle.v1.schema.json"),
}
SCHEMA_FILES = (
    "focus.v1.schema.json",
    "accessibility.v1.schema.json",
    "text-position.v1.schema.json",
    "file-grant.v1.schema.json",
    "window-lifecycle.v1.schema.json",
    "fixture.v1.schema.json",
)


class DuplicateKeyError(ValueError):
    pass


class EngineError(RuntimeError):
    pass


def _unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise DuplicateKeyError(f"duplicate JSON key {key!r}")
        result[key] = value
    return result


def load_json(path):
    try:
        return json.loads(
            path.read_text(encoding="utf-8"),
            object_pairs_hook=_unique_object,
        )
    except (OSError, json.JSONDecodeError, DuplicateKeyError) as error:
        raise EngineError(f"{path}: {error}") from error


def canonical_json(value):
    return json.dumps(
        value,
        ensure_ascii=False,
        sort_keys=True,
        separators=(",", ":"),
        allow_nan=False,
    )


def digest(value):
    return hashlib.sha256(canonical_json(value).encode("utf-8")).hexdigest()


def json_equal(left, right):
    return canonical_json(left) == canonical_json(right)


def json_type(value):
    if value is None:
        return "null"
    if isinstance(value, bool):
        return "boolean"
    if isinstance(value, int):
        return "integer"
    if isinstance(value, float):
        return "number"
    if isinstance(value, str):
        return "string"
    if isinstance(value, list):
        return "array"
    if isinstance(value, dict):
        return "object"
    return type(value).__name__


def matches_type(value, expected):
    if expected == "null":
        return value is None
    if expected == "boolean":
        return isinstance(value, bool)
    if expected == "integer":
        return isinstance(value, int) and not isinstance(value, bool)
    if expected == "number":
        return (
            isinstance(value, (int, float))
            and not isinstance(value, bool)
            and math.isfinite(value)
        )
    if expected == "string":
        return isinstance(value, str)
    if expected == "array":
        return isinstance(value, list)
    if expected == "object":
        return isinstance(value, dict)
    return False


class SchemaValidator:
    def __init__(self, schema):
        self.schema = schema

    def validate(self, instance):
        errors = []
        self._validate(instance, self.schema, "$", errors)
        return errors

    def _resolve(self, reference):
        if not reference.startswith("#/"):
            raise EngineError(f"unsupported external schema reference {reference!r}")
        target = self.schema
        for raw in reference[2:].split("/"):
            token = raw.replace("~1", "/").replace("~0", "~")
            target = target[token]
        return target

    def _probe(self, instance, schema, path):
        errors = []
        self._validate(instance, schema, path, errors)
        return errors

    def _validate(self, instance, schema, path, errors):
        if schema is True:
            return
        if schema is False:
            errors.append(f"{path}: schema rejects all values")
            return
        if not isinstance(schema, dict):
            errors.append(f"{path}: invalid schema node")
            return

        if "$ref" in schema:
            self._validate(instance, self._resolve(schema["$ref"]), path, errors)
            return

        if "const" in schema and not json_equal(instance, schema["const"]):
            errors.append(
                f"{path}: expected constant {canonical_json(schema['const'])}, "
                f"got {canonical_json(instance)}"
            )
            return

        if "enum" in schema and not any(
            json_equal(instance, candidate) for candidate in schema["enum"]
        ):
            errors.append(
                f"{path}: {canonical_json(instance)} is not in "
                f"{canonical_json(schema['enum'])}"
            )
            return

        if "type" in schema:
            allowed = schema["type"]
            if isinstance(allowed, str):
                allowed = [allowed]
            if not any(matches_type(instance, candidate) for candidate in allowed):
                errors.append(
                    f"{path}: expected type {'/'.join(allowed)}, got {json_type(instance)}"
                )
                return

        if isinstance(instance, str):
            if "minLength" in schema and len(instance) < schema["minLength"]:
                errors.append(f"{path}: string shorter than {schema['minLength']}")
            if "maxLength" in schema and len(instance) > schema["maxLength"]:
                errors.append(f"{path}: string longer than {schema['maxLength']}")
            if "pattern" in schema and re.search(schema["pattern"], instance) is None:
                errors.append(f"{path}: string does not match {schema['pattern']!r}")

        if isinstance(instance, (int, float)) and not isinstance(instance, bool):
            if "minimum" in schema and instance < schema["minimum"]:
                errors.append(f"{path}: {instance} is below {schema['minimum']}")
            if "maximum" in schema and instance > schema["maximum"]:
                errors.append(f"{path}: {instance} is above {schema['maximum']}")
            if "exclusiveMinimum" in schema and instance <= schema["exclusiveMinimum"]:
                errors.append(
                    f"{path}: {instance} is not above {schema['exclusiveMinimum']}"
                )
            if "exclusiveMaximum" in schema and instance >= schema["exclusiveMaximum"]:
                errors.append(
                    f"{path}: {instance} is not below {schema['exclusiveMaximum']}"
                )

        if isinstance(instance, list):
            if "minItems" in schema and len(instance) < schema["minItems"]:
                errors.append(f"{path}: array has fewer than {schema['minItems']} items")
            if "maxItems" in schema and len(instance) > schema["maxItems"]:
                errors.append(f"{path}: array has more than {schema['maxItems']} items")
            if schema.get("uniqueItems"):
                encoded = [canonical_json(item) for item in instance]
                if len(encoded) != len(set(encoded)):
                    errors.append(f"{path}: array items are not unique")
            prefix = schema.get("prefixItems", [])
            for index, item_schema in enumerate(prefix):
                if index < len(instance):
                    self._validate(instance[index], item_schema, f"{path}[{index}]", errors)
            if "items" in schema:
                items_schema = schema["items"]
                start = len(prefix) if prefix else 0
                if items_schema is False and len(instance) > start:
                    errors.append(f"{path}: additional array items are not allowed")
                elif isinstance(items_schema, dict):
                    for index in range(start, len(instance)):
                        self._validate(
                            instance[index], items_schema, f"{path}[{index}]", errors
                        )

        if isinstance(instance, dict):
            if "minProperties" in schema and len(instance) < schema["minProperties"]:
                errors.append(
                    f"{path}: object has fewer than {schema['minProperties']} members"
                )
            if "maxProperties" in schema and len(instance) > schema["maxProperties"]:
                errors.append(
                    f"{path}: object has more than {schema['maxProperties']} members"
                )
            properties = schema.get("properties", {})
            for required in schema.get("required", []):
                if required not in instance:
                    errors.append(f"{path}: missing required member {required!r}")
            for key, value in instance.items():
                child_path = f"{path}.{key}"
                if key in properties:
                    self._validate(value, properties[key], child_path, errors)
                    continue
                additional = schema.get("additionalProperties", True)
                if additional is False:
                    errors.append(f"{path}: unexpected member {key!r}")
                elif isinstance(additional, dict):
                    self._validate(value, additional, child_path, errors)

        if "allOf" in schema:
            for index, child in enumerate(schema["allOf"]):
                self._validate(instance, child, f"{path}<allOf:{index}>", errors)

        if "anyOf" in schema:
            outcomes = [
                self._probe(instance, child, path) for child in schema["anyOf"]
            ]
            if not any(not outcome for outcome in outcomes):
                errors.append(f"{path}: value does not satisfy anyOf")

        if "oneOf" in schema:
            outcomes = [
                self._probe(instance, child, path) for child in schema["oneOf"]
            ]
            successes = sum(1 for outcome in outcomes if not outcome)
            if successes != 1:
                errors.append(f"{path}: value satisfies {successes} oneOf branches")

        if "not" in schema and not self._probe(instance, schema["not"], path):
            errors.append(f"{path}: value satisfies a forbidden schema")

        if "if" in schema:
            condition = not self._probe(instance, schema["if"], path)
            branch = schema.get("then" if condition else "else")
            if branch is not None:
                self._validate(instance, branch, path, errors)


class Report:
    def __init__(self):
        self.checks = 0
        self.errors = []

    def fail(self, message):
        self.errors.append(message)

    def check(self, condition, message):
        self.checks += 1
        if not condition:
            self.fail(message)
        return bool(condition)

    def equal(self, actual, expected, context):
        self.checks += 1
        if not json_equal(actual, expected):
            self.fail(
                f"{context}: expected {canonical_json(expected)}, "
                f"got {canonical_json(actual)}"
            )
            return False
        return True

    def subset(self, actual, expected, context):
        self.checks += 1
        self._subset(actual, expected, context)

    def _subset(self, actual, expected, context):
        if isinstance(expected, dict):
            if not isinstance(actual, dict):
                self.fail(f"{context}: expected object, got {json_type(actual)}")
                return
            for key, expected_value in expected.items():
                child = f"{context}.{key}"
                if key not in actual:
                    if expected_value is None:
                        continue
                    self.fail(f"{child}: missing")
                    continue
                self._subset(actual[key], expected_value, child)
            return
        if isinstance(expected, list):
            if not isinstance(actual, list):
                self.fail(f"{context}: expected array, got {json_type(actual)}")
                return
            if len(actual) != len(expected):
                self.fail(
                    f"{context}: expected {len(expected)} items, got {len(actual)}"
                )
                return
            for index, (actual_item, expected_item) in enumerate(zip(actual, expected)):
                self._subset(actual_item, expected_item, f"{context}[{index}]")
            return
        if not json_equal(actual, expected):
            self.fail(
                f"{context}: expected {canonical_json(expected)}, "
                f"got {canonical_json(actual)}"
            )


def require(condition, message):
    if not condition:
        raise EngineError(message)


def check_step(report, actual, expected, context):
    report.subset(actual, expected, context)


def scope_chain(scopes, scope):
    seen = set()
    while scope is not None:
        if scope in seen:
            raise EngineError(f"focus scope cycle at {scope!r}")
        seen.add(scope)
        yield scope
        config = scopes.get(scope)
        if config is None:
            raise EngineError(f"unknown focus scope {scope!r}")
        scope = config.get("parent")


class FocusEngine:
    press_roles = {"Button", "Link", "Tab", "Option", "ListItem", "MenuItem", "TreeItem"}

    def __init__(self, case):
        initial = case["initial"]
        self.nodes = copy.deepcopy(initial["nodes"])
        self.node_map = {}
        for node in self.nodes:
            require(node["id"] not in self.node_map, f"duplicate focus node {node['id']}")
            self.node_map[node["id"]] = node
        self.scopes = copy.deepcopy(initial["scopes"])
        self.groups = copy.deepcopy(initial["groups"])
        self.state = copy.deepcopy(initial["state"])
        self.state.setdefault("agent", {"node": None})
        self.state.setdefault("window_active", True)
        self.state.setdefault("dialog", None)
        self.last_action = self.state.get("last_action")
        self.error = self.state.get("error")
        self.modal_stack = [self.state["dialog"]] if self.state.get("dialog") else []
        self.focus_restore_stack = [None] * len(self.modal_stack)
        self._validate()

    def _validate(self):
        if "window" not in self.scopes:
            raise EngineError("focus window scope is missing")
        for scope in self.scopes:
            list(scope_chain(self.scopes, scope))
        for node in self.nodes:
            require(node["scope"] in self.scopes, f"unknown scope for {node['id']}")
            if node.get("group") is not None:
                require(node["group"] in self.groups, f"unknown group for {node['id']}")
        for group_id, group in self.groups.items():
            require(group["members"], f"empty focus group {group_id}")
            for member in group["members"]:
                require(member in self.node_map, f"unknown group member {member}")
            active = group.get("active")
            if active is not None:
                require(active in group["members"], f"inactive group target {active}")
        human = self.state["human"]
        if human.get("node") is not None:
            require(human["node"] in self.node_map, "unknown initial human focus")
        if self.state.get("dialog") is not None:
            require(self.state["dialog"] in self.scopes, "unknown initial dialog")
            require(
                self.scopes[self.state["dialog"]].get("trap", False),
                "initial dialog does not trap focus",
            )

    def _scope_open(self, scope):
        if self.modal_stack and not any(
            ancestor == self.modal_stack[-1] for ancestor in scope_chain(self.scopes, scope)
        ):
            return False
        for ancestor in scope_chain(self.scopes, scope):
            if (
                self.scopes[ancestor].get("trap", False)
                and ancestor not in self.modal_stack
            ):
                return False
        return True

    def _eligible(self, node):
        return (
            node.get("focusable", False)
            and not node.get("disabled", False)
            and not node.get("hidden", False)
            and self._scope_open(node["scope"])
        )

    def _tab_order(self):
        ordered = []
        for node in self.nodes:
            if not self._eligible(node):
                continue
            group_id = node.get("group")
            if group_id is not None:
                group = self.groups[group_id]
                if group["tab_stop"] == "active" and group.get("active") != node["id"]:
                    continue
            ordered.append(node["id"])
        return ordered

    def _apply_group(self, group_id, active):
        group = self.groups[group_id]
        group["active"] = active
        for member in group["members"]:
            self.node_map[member]["selected"] = member == active

    def _set_focus(self, target):
        node = self.node_map.get(target)
        if node is None:
            self.error = "not_in_tree"
            return False
        if not self._eligible(node):
            self.error = "not_focusable"
            return False
        human = self.state["human"]
        human["node"] = target
        human["scope"] = node["scope"]
        if node.get("group") is not None:
            self._apply_group(node["group"], target)
        return True

    def _dispatch_press(self):
        node_id = self.state["human"].get("node")
        if node_id is None:
            self.error = "not_focusable"
            return
        node = self.node_map[node_id]
        if not self._eligible(node):
            self.error = "not_focusable"
            return
        if node["role"] not in self.press_roles:
            self.error = "action_not_supported"
            return
        if node.get("group") is not None:
            self._apply_group(node["group"], node_id)
        self.last_action = f"press:{node_id}"

    def _move_in_group(self, delta):
        node_id = self.state["human"].get("node")
        if node_id is None:
            self.error = "not_focusable"
            return
        node = self.node_map[node_id]
        group_id = node.get("group")
        if group_id is None:
            self.error = "not_in_group"
            return
        group = self.groups[group_id]
        members = [
            member
            for member in group["members"]
            if self._eligible(self.node_map[member])
        ]
        if not members:
            self.error = "not_focusable"
            return
        if node_id in members:
            index = (members.index(node_id) + delta) % len(members)
        else:
            index = 0
        self._set_focus(members[index])

    def _move_group_edge(self, end):
        node_id = self.state["human"].get("node")
        if node_id is None:
            self.error = "not_focusable"
            return
        node = self.node_map[node_id]
        group_id = node.get("group")
        if group_id is None:
            self.error = "not_in_group"
            return
        members = [
            member
            for member in self.groups[group_id]["members"]
            if self._eligible(self.node_map[member])
        ]
        if not members:
            self.error = "not_focusable"
            return
        self._set_focus(members[-1] if end else members[0])

    def _open_scope(self, scope, target):
        if scope not in self.scopes:
            self.error = "unknown_scope"
            return
        previous_focus = copy.deepcopy(self.state["human"])
        self.modal_stack.append(scope)
        self.focus_restore_stack.append(previous_focus)
        if not self._set_focus(target):
            self.modal_stack.pop()
            self.focus_restore_stack.pop()
            return
        self.state["dialog"] = scope

    def _nearest_focusable_ancestor(self, scope):
        if scope not in self.scopes:
            return None
        for ancestor in scope_chain(self.scopes, scope):
            for node in self.nodes:
                if node["scope"] == ancestor and self._eligible(node):
                    return node["id"]
        return None

    def _close_scope(self, scope):
        if not self.modal_stack or self.modal_stack[-1] != scope:
            self.error = "no_open_scope"
            return
        self.modal_stack.pop()
        previous_focus = self.focus_restore_stack.pop() or {}
        config = self.scopes[scope]
        restore = config.get("restore")
        self.state["dialog"] = self.modal_stack[-1] if self.modal_stack else None
        if restore is not None and self._set_focus(restore):
            self.error = None
            self.last_action = f"dismiss:{scope}"
            return
        if previous_focus.get("node") is not None and self._set_focus(
            previous_focus["node"]
        ):
            self.error = None
            self.last_action = f"dismiss:{scope}"
            return
        fallback_scope = previous_focus.get("scope") or config.get("parent")
        fallback = self._nearest_focusable_ancestor(fallback_scope)
        if fallback is not None:
            self._set_focus(fallback)
        else:
            self.state["human"]["node"] = None
            self.state["human"]["scope"] = None
            self.state["human"].pop("selection", None)
            self.state["human"].pop("composition", None)
        self.error = None
        self.last_action = f"dismiss:{scope}"

    def _key(self, event):
        key = event["key"]
        shift = event.get("shift", False)
        if key == "Tab":
            order = self._tab_order()
            if not order:
                self.error = "not_focusable"
                return
            current = self.state["human"].get("node")
            if current not in order:
                target = order[-1] if shift else order[0]
            else:
                delta = -1 if shift else 1
                target = order[(order.index(current) + delta) % len(order)]
            self._set_focus(target)
            return
        if key in {"ArrowLeft", "ArrowRight", "ArrowUp", "ArrowDown"}:
            current = self.state["human"].get("node")
            node = self.node_map.get(current)
            if node is None or node.get("group") is None:
                self.error = "not_in_group"
                return
            orientation = self.groups[node["group"]]["orientation"]
            if orientation == "horizontal" and key not in {"ArrowLeft", "ArrowRight"}:
                self.error = "not_in_group"
                return
            if orientation == "vertical" and key not in {"ArrowUp", "ArrowDown"}:
                self.error = "not_in_group"
                return
            self._move_in_group(1 if key in {"ArrowRight", "ArrowDown"} else -1)
            return
        if key == "Home":
            self._move_group_edge(False)
            return
        if key == "End":
            self._move_group_edge(True)
            return
        if key in {"Enter", "Space"}:
            self._dispatch_press()
            return
        if key == "Escape":
            if not self.modal_stack:
                self.error = "no_dismissible_scope"
                return
            self._close_scope(self.modal_stack[-1])

    def apply(self, event):
        self.last_action = None
        self.error = None
        kind = event["kind"]
        if kind == "key":
            self._key(event)
        elif kind == "focus":
            self._set_focus(event["node"])
        elif kind == "open_scope":
            self._open_scope(event["scope"], event["focus"])
        elif kind == "close_scope":
            self._close_scope(event["scope"])
        elif kind == "window":
            self.state["window_active"] = event["active"]
        elif kind == "agent_focus":
            target = event["node"]
            if target is None:
                self.state["agent"] = {"node": None}
            else:
                node = self.node_map.get(target)
                if node is None:
                    self.error = "not_in_tree"
                else:
                    self.state["agent"] = {"node": target, "scope": node["scope"]}
        else:
            raise EngineError(f"unknown focus event {kind!r}")
        return self.snapshot()

    def snapshot(self):
        return {
            "human": copy.deepcopy(self.state["human"]),
            "agent": copy.deepcopy(self.state["agent"]),
            "window_active": self.state["window_active"],
            "dialog": self.state.get("dialog"),
            "last_action": self.last_action,
            "error": self.error,
        }


ROLE_ACTIONS = {
    "Button": {"focus", "press", "show_menu", "scroll_into_view"},
    "Link": {"focus", "press", "show_menu", "scroll_into_view"},
    "MenuItem": {"focus", "press", "show_menu", "scroll_into_view"},
    "Tab": {"focus", "press", "scroll_into_view"},
    "Option": {"focus", "press", "scroll_into_view"},
    "ListItem": {"focus", "press", "scroll_into_view"},
    "TextBox": {"focus", "set_value", "scroll_into_view"},
    "Dialog": {"focus", "dismiss"},
    "TreeItem": {"focus", "press", "expand", "collapse", "scroll_into_view"},
    "Menu": {"focus", "show_menu", "scroll_into_view"},
}
DEFAULT_ROLE_ACTIONS = {"focus", "scroll_into_view"}
INTERACTIVE_ROLES = {
    "Button", "Link", "Image", "ListItem", "Option", "TextBox", "Dialog",
    "MenuItem", "Tab", "TreeItem", "Cell", "ColumnHeader",
}


def _walk_nodes(root):
    stack = [root]
    while stack:
        node = stack.pop()
        yield node
        stack.extend(reversed(node.get("children", [])))


def _filter_accessibility(root):
    if root.get("hidden", False):
        return None
    result = copy.deepcopy(root)
    result.pop("hidden", None)
    children = []
    for child in root.get("children", []):
        filtered = _filter_accessibility(child)
        if filtered is not None:
            children.append(filtered)
    if children:
        result["children"] = children
    else:
        result.pop("children", None)
    return result


def _normalize_states(states):
    result = {}
    for key, value in states.items():
        if key == "checked":
            result[key] = value
        elif key == "live":
            if value != "off":
                result[key] = value
        elif value is True:
            result[key] = True
        elif not isinstance(value, bool):
            result[key] = value
    return result


def _normalize_accessibility_node(node):
    result = {
        "id": node["id"],
        "role": node["role"],
        "name": node["name"],
        "bounds": list(node["bounds"]),
    }
    for optional in ("description", "value"):
        if optional in node:
            result[optional] = node[optional]
    states = _normalize_states(node.get("states", {}))
    if states:
        result["states"] = states
    actions = [action for action in ACTIONS if action in set(node.get("actions", []))]
    if actions:
        result["actions"] = actions
    result["children"] = [
        _normalize_accessibility_node(child) for child in node.get("children", [])
    ]
    return result


def _find_accessibility(root, node_id):
    def visit(node, parent):
        if node["id"] == node_id:
            return node, parent
        for child in node.get("children", []):
            found = visit(child, node)
            if found is not None:
                return found
        return None

    return visit(root, None)


def _preorder_ids(root):
    return [node["id"] for node in _walk_nodes(root)]


class AccessibilityEngine:
    def __init__(self, case):
        self.raw_tree = case["initial"]["tree"]
        self._validate_raw(self.raw_tree)
        self.tree = _filter_accessibility(self.raw_tree)
        require(self.tree is not None, "accessibility root is hidden")
        self._validate_exposed(self.tree)
        self.focus = None
        focused = [
            node["id"]
            for node in _walk_nodes(self.tree)
            if node.get("states", {}).get("focused", False)
        ]
        require(len(focused) <= 1, "more than one focused accessibility node")
        if focused:
            self.focus = focused[0]
        self.action_log = []
        self.last_result = {"ok": True, "error": None}

    @staticmethod
    def _validate_raw(root):
        seen = set()
        for node in _walk_nodes(root):
            require(node["id"] not in seen, f"duplicate accessibility node {node['id']}")
            seen.add(node["id"])
            require(node["role"] in ROLES, f"unknown accessibility role {node['role']}")
            bounds = node["bounds"]
            require(len(bounds) == 4, f"invalid bounds for {node['id']}")
            require(bounds[2] >= 0 and bounds[3] >= 0, f"negative bounds for {node['id']}")
            states = node.get("states", {})
            for key, value in states.items():
                require(key in STATES, f"unknown accessibility state {key}")
                if key == "checked":
                    require(
                        isinstance(value, bool) or value == "mixed",
                        f"invalid checked state for {node['id']}",
                    )
                elif key == "live":
                    require(
                        value in {"off", "polite", "assertive"},
                        f"invalid live state for {node['id']}",
                    )
                else:
                    require(isinstance(value, bool), f"invalid {key} state for {node['id']}")

    @staticmethod
    def _validate_exposed(root):
        focused = 0
        for node in _walk_nodes(root):
            actions = node.get("actions", [])
            require(len(actions) == len(set(actions)), f"duplicate action on {node['id']}")
            for action in actions:
                require(action in ACTIONS, f"unknown action {action} on {node['id']}")
                allowed = ROLE_ACTIONS.get(node["role"], DEFAULT_ROLE_ACTIONS)
                require(
                    action in allowed,
                    f"action {action} is invalid for role {node['role']} on {node['id']}",
                )
            if node["role"] in INTERACTIVE_ROLES:
                require(bool(node["name"]), f"interactive node {node['id']} has no name")
            if node.get("states", {}).get("disabled", False):
                require(not actions, f"disabled node {node['id']} exposes actions")
            if node.get("states", {}).get("focused", False):
                focused += 1
        require(focused <= 1, "more than one focused accessibility node")

    def _set_focus(self, target):
        for node in _walk_nodes(self.tree):
            states = node.setdefault("states", {})
            if node["id"] == target:
                states["focused"] = True
            else:
                states.pop("focused", None)
            if not states:
                node.pop("states", None)
        self.focus = target

    def _select_sibling(self, node, parent):
        if parent is None:
            return
        for sibling in parent.get("children", []):
            if sibling["role"] != node["role"]:
                continue
            states = sibling.setdefault("states", {})
            if sibling["id"] == node["id"]:
                states["selected"] = True
            else:
                states.pop("selected", None)
            if not states:
                sibling.pop("states", None)

    def _snapshot(self):
        normalized = _normalize_accessibility_node(self.tree)
        node_ids = _preorder_ids(normalized)
        return {
            "tree": normalized,
            "tree_digest": digest(normalized),
            "focus": self.focus,
            "values": {
                node["id"]: node["value"]
                for node in _walk_nodes(normalized)
                if "value" in node
            },
            "selected": [
                node["id"]
                for node in _walk_nodes(normalized)
                if node.get("states", {}).get("selected", False)
            ],
            "expanded": [
                node["id"]
                for node in _walk_nodes(normalized)
                if node.get("states", {}).get("expanded", False)
            ],
            "node_ids": node_ids,
            "action_log": list(self.action_log),
            "last_result": dict(self.last_result),
        }

    def apply(self, event):
        self.last_result = {"ok": True, "error": None}
        node_id = event["node"]
        action = event["action"]
        found = _find_accessibility(self.tree, node_id)
        if found is None:
            self.last_result = {"ok": False, "error": "not_in_tree"}
            return self._snapshot()
        node, parent = found
        states = node.get("states", {})
        if states.get("disabled", False):
            self.last_result = {"ok": False, "error": "disabled"}
            return self._snapshot()
        if states.get("readonly", False) and action == "set_value":
            self.last_result = {"ok": False, "error": "readonly"}
            return self._snapshot()
        declared = node.get("actions", [])
        if action not in declared:
            self.last_result = {"ok": False, "error": "action_not_supported"}
            return self._snapshot()
        allowed = ROLE_ACTIONS.get(node["role"], DEFAULT_ROLE_ACTIONS)
        if action not in allowed:
            self.last_result = {"ok": False, "error": "action_not_supported"}
            return self._snapshot()

        if action == "focus":
            self._set_focus(node_id)
        elif action == "press":
            if node["role"] in {"Tab", "Option", "ListItem", "TreeItem"}:
                self._select_sibling(node, parent)
        elif action == "set_value":
            if node["role"] != "TextBox":
                self.last_result = {"ok": False, "error": "action_not_supported"}
                return self._snapshot()
            require("value" in event, f"set_value action on {node_id} has no value")
            node["value"] = event["value"]
        elif action == "dismiss":
            if parent is None or not node.get("transient", False):
                self.last_result = {"ok": False, "error": "action_not_supported"}
                return self._snapshot()
            restore = node.get("restore_focus")
            parent["children"] = [
                child for child in parent.get("children", []) if child["id"] != node_id
            ]
            if restore is not None and _find_accessibility(self.tree, restore) is not None:
                self._set_focus(restore)
            elif self.focus is not None and _find_accessibility(self.tree, self.focus) is None:
                self._set_focus(None)
        elif action == "expand":
            node.setdefault("states", {})["expanded"] = True
        elif action == "collapse":
            node.setdefault("states", {})["expanded"] = False
        elif action in {"show_menu", "scroll_into_view"}:
            pass
        else:
            self.last_result = {"ok": False, "error": "action_not_supported"}
            return self._snapshot()
        self.action_log.append(f"{action}:{node_id}")
        return self._snapshot()


UNICODE_VERSION = "16.0.0"
ZWJ = "\u200d"
_CONTROL_CLASSES = {"Control", "CR", "LF"}
_HANGUL_L = ((0x1100, 0x115F), (0xA960, 0xA97C))
_HANGUL_V = ((0x1160, 0x11A7), (0xD7B0, 0xD7C6))
_HANGUL_T = ((0x11A8, 0x11FF), (0xD7CB, 0xD7FB))
# Unicode 16.0.0 Grapheme_Cluster_Break, Extended_Pictographic and
# Indic_Conjunct_Break ranges, generated from the UCD 16.0.0 files and stored
# as zlib-compressed, base85-encoded JSON.
# Sources:
# https://www.unicode.org/Public/16.0.0/ucd/auxiliary/GraphemeBreakProperty.txt
# https://www.unicode.org/Public/16.0.0/ucd/emoji/emoji-data.txt
# https://www.unicode.org/Public/16.0.0/ucd/DerivedCoreProperties.txt
_GRAPHEME_UCD_B85 = (
    "c-rk-OUrG?as4lMya&5qRb8H%7!nc)&L9vYj3Nu=Vsj-F4FbmhJ+;=V5*lWZU>v@|sjjtm?|yf^y3e0KefwWOef#AP-"
    "~QqEKYae?r|-"
    "Y}@#`P{<MTJ4e)YTG4T~p#Up>DYzMuRhcjuW82zfgX2>5;Tc@psF&F4wThdtNc0p5luKQ8#V`8=*CAMg7<AmlSY2>4<CfRK-sd_5"
    "05k1IaFqm?mH&Qv+`9pI<<1%8RY$q(k)BlB<Zw&#<CdF<>5guH<_@;<X1pC<l-"
    "XT83%9A88H1V6<i|61Zt@>_XOR}%5avsM0Po+IACtFDc@w(2^l>!_TAa*oP5DCa2uaquo4-"
    "yVHy_|{(W1H8&Hlw)cq`s=1P7}{Ve6LaCFavbHj%5jwA`quHSt1phexXN*qbCu^J&(-"
    "tG=PLiA{7`!W?Fsb@^PWUJz73ThC|~n_G4FTq+dJ~xJNfO!d?gXT!Ef;gyoq=4F8+eQ;&WZy#XjCOz^i=B@74TX%x^Aq@&|b|FBk"
    "K2kLtx*x>`&3px$%DXWy^J|2pz(3@^s;Y78&N@M;V%#xRL^wAs~WN1I*aa4`;7?YU^rRrwd?U$yz7%~$1Ll&?K_FUq+pCs2;Y`C^"
    "=th({Yj`2+bi{(<oi?XP$@_#-~^=LRO9dq2q)pJN-Em%zNlRQ`$lnv1|(gyteJ7omL=3;EX;f57Y8g>RSYTBvKOoP~0h%2_N&ZQf"
    "|}e#Pflh4w`l`5}ISpW+vIm1!tbdm*qF!j&KMm_$7CYfb}m8k*C<oQCEuFn3ABqiveIz}$uAE--"
    "hY{Q{W@A|8Fb`u6f$wFi4ABqsxMGBjU-`3lL*fXoce-FP8<K}VrUGz)E_UC4+`Xsm~{kQ2Gk<ae{a%V`3w?+$A?Rm0&s?ukr|ZQ)"
    "EHWlpP{#u}_zonnVn=&~)h+HzU@t=cbZxN6y0$T^nk8yoM&F2veL)jpi>T<=bbU{KaR*!QGI2>lz?zwzcqA{7eer2HCl<su~&+VP"
    "MQMG6qoLW@Y>SxVlANfgeVuB0(O_Q5?)W(lvx8+b02?h_qH;)OjPCBkc?{7hEkEqn^6R$<clUGKTZ$vE*<Pkq0vZ(G&BFYDX!77n"
    ")myj9;BEH9J7i{GDh8ngbht9(vRCN+Ag2UVVVW4*U(?{W6eyMM0!Nq>@Y;oCTb>w9QYC5?yhXgq~y<0X6=n{bzJD!<$3)jsd?UFC"
    "b1?<(KBd{_BB{?NWmx<8r^cW-"
    "=!yS}UXZnsDCBYjLp^+k_YXuP8P6Y5WN`JwWo%L|rwN8vjPSN(Uge(7p5TX;8Se{Rp`)qLI_zpL@PJ$_f?cYD09#_M)}ZWQkN)Su"
    "h^x$4giYwW^RJ~SSa(Rd24#w<_zh0GA{{9F0=Y`lc~`(5Af#z*)xHeqYb_QmP?j_Ny||0sWtUugWI$0syC(d#L+p5k`>SM~RPhW1"
    "g?SmpKl39TRLBru`z>ir(t@6q!SnvV$8cd3++c;hR48wc?ig~t@`@5d3g#xC67kNQ3ePt`Zy#zVNvpDKUO#*29O`>pr8-"
    "*3IQ##VSW-oo8pQ+rE3B!l_7<E{3jt`Q!Mr?5A^!quNtIm9)e$t>a3nDvj_<z1C``#tqVZpUiRq~glN8(-"
    "nuIE1VIN&S(@ZhVBhysh$fm$y~k?((+EJJtS4b%>;~+IPDAqw-IGf9m^gkEuO9{!`;Wd;F)yfA;uKjsGn9nT!i}dtL1<d60er%U?"
    "Y|OY^fv<zJKKt$7=>eQVYHt~G>r<0E_;>-!$BrSWS0dzbpR%o@9J*JrBFyFOQa-"
    "JhlYEbsiT{L%SC`J?+6>R-vvWVUdZ7b>sEXKQ?Rujj4xyx-mU2wP*efA{{}+Mm1k=hpt*y+611=Pvz`%ogtQr^;Wop7vV8{a)j}c"
    "YnY2eXrlW>wUN9s6D+tx7O$G^|ZB~cFEghI3C+;J~!>TOm1V2_rBe~tN!)=+}fY}c70d%^?u#julsg=SM}X4|Em0!uRGMf==Ox#6"
    "P-UQfA#lh{uI+8W5U*$^L1JtAIalP8ZY77nB||I&!hP~v&+|hIkU^3Dt~(8E8OMHDzDqS)ZU)&qxn8-"
    "HQvIz@e%I&wcpO_`j_f&`6v4mNn_RD^6yCgoz@3O`r!2XI$B?+*VEB@YWp=Ajo<0^9JS|kdyd+3x;;njX?buY4^GRwBYAgveIBjP"
    ")AH^}-kp{oNAlye{5z6=r`PAv`aCTUO#QX8caj;xv+)u>jZN4ZyRbLD!nbh<SN}}oWj$V|@v`2Jru}HGFHHKvT3?v-"
    "h4uKF#@Bj$P2+1lo~H3M>;9SgXI;Ok{?_*<eQ!Pfrt!BPf7AF|kGE;Ot@X1>Kbv=cSN@hCCi!74zfJPnTArBXiQUeBmH&2sLj7s^"
    "Zj$fT^4uiPt>uMDURZQ{X%DBBUH$cU39rUmcsD-6RlmzV@wV4o_L`5=*o3XI>T7-"
    "A(g)u1!zDkw?K78s<}LqS^50v&xa5nsJaNerFaP)=imRlt%4_-Hk`LbYpUeL9))y{);l18{SN`sg*1PxmcCByk_3T>D-"
    "s{=5p1s$vYyEn!U)TC=fAz{=z3rb~`KP!2(<}e<wtsr%pJvkKYkhj_uPgo1{?S#u;kNyLWxuCar1=j9j*xicD|{OV@$CE@&rB*7@"
    "=_ng=<){R0h!c$hH7S=4S=D&5gosXsrJm6jhFCg%<@;Q&twkqcngmqJQ`2oDt~ePW#Wym@NLZgwS5<|?=tE4Ti=&_OlAqM##^}SQ"
    "*db2d?%y!m%K{Gg*(5-r{ginsDHQHd)3|^pQZ6>doE<pA!)4dquWpWAljY_*>gx5PvO~k39rUm*c-"
    "DwdvyMx{Iy?`VSo4P@|Vi*@!J}|w%0=TTDr^KK8@c#UH?)2J)T?RxvjAYd)Mcx&$~WXeLcQg<J<OG$Ucj<&qDSYlE#(4`>**pz5b"
    "5YU)v)gdn8&vhV)~!{tM~9X#E$`f6@9aq~9{RjX8g<&qDevT3?0qRkVHz>8CL7{I2{x9;WeV{T0$*(fTN)kB}5*yeV2gh4fRjz6j"
    "}yOm1U-@4X*g`_V_gA9`Q%KP3O7<$Xxr*V!Ez7xu;+Pw)Ne+OJ;rVlrE}+qcxd-R;?GPw!vF6LDBqSnJPw{rRc)-"
    "9F7v#~(xS$7p#TlIPL!$58w+T0SSE_FLyS<+sl7%I{sDtG-"
    "^ZuJ!7@K3(gx;(zJgV!fqw%<{f^K7IGizkmAGpFjQjw>%}zFBhKv`ui_G{rLT#@a%mQCx5h`_tSCbXQ&5QE?O(JOl6naNGleEXUi"
    "!uuFh;TG4M`);rw~&{COeIQl6Zlibvd3RLO_(1oDLPq*P1S9DMGST#}?j>4`j`w-"
    "DYPw%RX(fe0P44`VSliG*W6Vn7#XqI05=bG{!XjgRnYY{aXu;Y4v%Y&iyFUomr_IM#p1(|HUk=2!=PLse=hsS1Y_JKfx^N#EF_CB"
    "P`IN?6hL+%g>Lc5anPm*dDFFif3k(kN=m5Xa&3s71;pSq1|Rhes_wE;StpXJ0bUmC<*h@~#9*z+DOEpKq>;oaaM6#Wo1}EGNklkL"
    "OqXCGX-Rc~0&e>7peG@~NJt7R;R4<~dc)L^+F2>s)C9fr#JWxA^>ax$>l$10o*Zazjk0w<%>d5lR3dA9&7%m&pdd#b?_Nm1QOYp6"
    "!Gi3_?C#)~O{o;m(1OPtiOzFVk|Bf`~uh+0LA*<d^a+Jg1{N;f8^bPZc&Lpfhps%7ZbKBY<<6XUZtW8Ot+uiC|)`r;N!7({Sn_0|"
    "EC3!FBLAP5LB9yo1;CTyIkc*As`;AmRf&`;NovsYB_sC9_@y=F<+$=RqR^#vyn;Pmz*@bs-"
    "c!6$oEAp<FtkTrfG849<mc?ou!}w?FtLKF0(^JicW+*T^jiA|B#v>G{TU8X1`w_#mI+dP#7tk?S@I%f}@Y5c0WCLBuccOZ*1E#T$"
    "6mHBruV<#&{$cINzmKjM*}^O&aRN&f2FG>4ahlMAM467e_Nxfm2$D_y{)0N;Z7mxSLU6bC|nfFI&hg(hKL8~xo}8w=|eMEn7N#Am"
    "%{>p8|v!H_gzvo8vCEX%zEB0kGkz+k~WUvj1wT$d%sW#Mwl(xKPFMUv%e|HbpmHMy{Ume$Y0<%K1uW#I^C>GHzD>1uYD{l!tp(!s"
    "~VL46YDhl{i1;AFC%-18W>-"
    "1YYX0Y7qoZLNom^^ij~$Y=RU^gPFEYi(?V)sr0ZIsQpd?@k%^>^a2eID?4CbB=8$4&KS5d<DaIp!}dNIJj_;<cbgQdY)}Qy7+K#@"
    "!{xT>frLi(IJrG<lp4L*_&fxI%+qZv?p=$x!*y=r;dEN#%yF=ro#t=Zc5_f@tkclgwT^v!RCH?K)}P4Hw9ud$^4sbGlW=82E1XtC"
    "1E)*CCwO!%4C6OIWWOYm#Pfrm&y1txY8y^+F*8>oM?lIWzt`U<JGiPl^<p5vXbGlk6r4cObon<&u=f+r$w5gCRt=@mp>rl5BPeX-"
    "v;+`CIkEsk8fS&q>eUS7%^N7F<lJ7ng3G<{f=WRf4K+KRDP4EZ1*?Ut!s|bWXAKW=XZji;um<d$05f+#BcERJirI}+^0#Fc;un6>"
    "bXpxB+N4>cslW(oAYrUAoxNX<Xk#jNtdI@YXC0UlBRQhD~B%=1JCvwcsUAb^TDX2A;lwvtNa)4VG<MX;9Y#0NIE3o5kUw1$ASMjD"
    "ttW{Z5-uH4ch9XP2<JL@mhUhV-xA!W>iy7XNtoY8`54cbb*HUs%7VrQsZQr!w1TJKM^|u<#+2%wMklN6YWAl6hdhnftpY*Yf>T%6"
    "zCCJcsIAcgR<GBZPHG8@ov3(hjXT+Ti>l57gC{M&QM$6VUrdzB9*e)7CF~Q`R=HlJNRAb9gG=JD}??XSKp5>BGq>;+H$Vif?K4dL"
    "@6R3QX#&xewV6mFMm}g;*y}s=^Sf0kx2P&sAbMp%ihV<h}6zpc{xg;g)Y$*LMi(#SvDacx3sVwT!Tuw<YK&8LsIShvr{C4N~U3MN"
    "r@)Jf=S<}Cq9Apl;n8>qNn68&xJu}p$o+RWeUM}rG=0NQIuTE`fw^qgxd_Dl6hgs*^(&Dtj8*lX0a%+mP@K(6<BDdE#TLHh9usCI"
    "FoMA^irU`CFvlZ>(VPyCn{-&cGksITx&w@ckDt=q?~u6K3(H9-"
    "d{A_TqKH#oUv3&ur1PgxiVe|LTS28A#Up8TBZ)+`AUkt5~Xj+UMRezl4_YAqEm7?g=NxJ$cU_v6M3OaMEUu`vn4G=@&4)^&TvVE9"
    "5s}DeIX1%CFN5y0-"
    "4&mZ4%8wn`jF;%G{+X_9ePPxm+Jm)qoQ`P_^t_lydGagzrv`#0kEOdKY?EWd>Si)lOq?t$GXjNm}R<srHnk52?_^Sj*Q*HOH3eC?"
    "L~GG<P8*s+<R<$PR%1qcU8r4N>N;HE}oJ?RvNM?i6w&wd}G?UGz<Pf{_^VMl(&5&g-"
    "&YN*T=2(3K6Oi)ag>ElHJgLah(kd`N|)h3A4AR=^`=)xx{A^e#>FhqTZps&{B7Xd&jTR^zmqw9p|c3m{$3q*ghNIkg4{qGm~#a;6"
    "3&;<)6pM(w&Vlqq({&^1(~PUM9y5x<+<jk9*+9O-~2RXZomj`_3Qkq#88P~baV@XvG;X^zt6A3&6RnHt}jYDmQk<dyR>=hZvt{-"
    "jz3ljAw18?)yJrj7z~4qq6^>K%6KR4~pbSIE@WGo&a*m$H#gqE+Y+ag-"
    "L$M7(rA(n}<J3ip$|JXoZQD1@*=%A@s_E9?P1g@Q;qQ!_lIM3fq<q{c#o8&tL&&fmSfI;28Y$cenrB~m*NWY1Ex0wJ@>z*(aJ(lz"
    "cEH$);O7=vCf3_4JT#3sH2H6h%5Pmh-"
    "2wT<4A3gLEo(yPC7T>hWq)}K3Y6M9P~GhR0owv$DuD+HM+QU%6{b;OYZ9mXD#*?0+`#zCwjImG|;ULkTYg%zd4e@-"
    "4IsxJ_KVxo}i(2>vRBbK2flhId9uq7WQg&D#{QkX|Fqp#4y*d?wbD=fi>i8V&Zct(ZXlW}6T56ls^#>!tI_N6OutB>%Ou8gfwN6J"
    "fA3RYh!$nN6%RZ+#6{xaH=iN4>uGPL{3&>1}PI5qzBOdfHZzT)K(x{|2BARwN~u&T;OJQaU-"
    "8GQfM^XVUd!&o&gcmw|PkKg`KVb#I2m7_>L<L)v7a~U~;m#%=~e5RJtL;wav!4d>T-"
    "ZDWZjg?uZ%c8Ne%CMj(rVu97oYZ2JKnx1RD1kUA5J!o!m!eGKBW-"
    "$!q@OoFg~I9$yt#ol`uE#!zx(|Cm#_cy`@jG4htJ=9{nPh9va7g(&5M@M`I+rse)#&E&tJa#r>}qfBi`q1I^v_QIOsx5bcr|cjN9"
    "RA_gvg#nIMLGD-Mcyr{cJ{UX;WX?_7v?Zt;wRR$LR$RlZHcCaJ?Gt|EXa?)V}GITd#th&$>zzLoEeyNZZ4RvZyANVV-"
    "=#2~L?jVSYm;(XbLrGsgT-"
    "15EXdM#ZTrSM(444R{{5End(1tQL;m{zJD#P%wN2VU_iTqRt(NSKL(SG*0ew53=Y6it$$*xNwtZHm8GPOp~M1g~Xw@SL_gg>gyWg"
    "=<9X9L3lWFFamxHN?*phr?Jc{kd!5n(~sJzXEO3h2V|<L2OC3jrdIxQ@m;-"
    "UbPg9f`h9A5}3&#;t?xiT)|)tng04<xKfuye9BUj@0iI2AByYXx%`K8P7uqf_zmJQ+>(Yr$e9k-"
    "46$ePilYpe|HI0MfYVS`EzMt9a!~d<LvXY+iMHIPSyT3pftM9Sqp3FAOXH)qA$OtlCJYZ9lsn?1F0BR6e9=EI-"
    "<`hnTfQ`e8EBz<>8+PXPG5SJUyqY^((<!6{p>>LrDr_~@tvXy3pchvZ~4;nvwfEL%y&_~Ehcz*eTV-Cf=2nhd}r<H(zliOyb)Xn^"
    "+G|v_bo4Y63z1cCVjs~42rGt_KYE~ik;n;UfX!fzdJ-$UfZM(r<@3Lf|h3n>*y`(h<^?8`fCupH~MK_h~CLt-U&t?-"
    "d9J{Hqj}6>(aw2FN)sKE-#UGFleDeRK6HJGhGcp%6BdgWYgQ*<?S8Vdr8~>nN$L^&?Zt_oC-pb3ivbhV`ig6RNl#ASa0p}RR(>Pi"
    "vDfB+x^antWXd|`7xJ%Od<HMLoo*UEc8{>&a^1-"
    "ZffMy9&q|9g`kjz;??j(=z;7;lc;?T1s!+oK!zh_HKvz=cjdzkM9WCa%b;IzTX7C5&RL4{rQ)pJi&oFK`~wI$P%pp2=vPGf72N1n"
    "-U7yDDs~1xfvBwaMK7cJfPW{^BN*ia7<~XMtAEi4Xghz<&M%MP$|EQ{A1h?l=w|9fx9s(o_IfFJ8?@JFsry59f688m^4IlQSmQ)G"
    "V1D^8=U0(aSk4O;v-"
    "JPJ{p&wK@85|(Y$JO3)nA@ZpTE@c{`X)0Gi``3Kgl$}apRKuMPzWwP@A}EJ#{Z<!mpg#2ovVW)P3fO+sjjTV=^)DI`YJ~YV^bn-"
    ">Lh(6KXAqju>%V>QhIOI3m?jz<<lYhmI{_8Yn-GoTrYQagF`KT~_iqQoUs|z?{*4iEx$isfkJx_~M8$bi|0GM{Yn|7kfZx4&Zoc3"
    ">^*fW`mx?J6*a1u<*yeh5x>NoZtVo&+q@2&g}md&*}dU&gTCH&g1X@yYu*uGx(1)_>VLAk2Cnc+8KP=h976}A7}6%XYe0q@E>RJA"
    "7}6%XYe0q@E>RJA7}6%XYe0q@c;8O_|ISd`0bC1Cja7(HNX5r%rF03@{2!$;C~iB|JmZ_KPY_lm%scsbz<vi"
)
_GRAPHEME_TABLES = None


def _range_table(ranges):
    ordered = sorted((int(start), int(end)) for start, end in ranges)
    return [item[0] for item in ordered], [item[1] for item in ordered]


def _grapheme_tables():
    global _GRAPHEME_TABLES
    if _GRAPHEME_TABLES is None:
        encoded = zlib.decompress(base64.b85decode(_GRAPHEME_UCD_B85))
        data = json.loads(encoded.decode("utf-8"))
        gcb_ranges = []
        for name, ranges in data["gcb"].items():
            gcb_ranges.extend((start, end, name) for start, end in ranges)
        gcb_ranges.sort()
        _GRAPHEME_TABLES = {
            "gcb_starts": [item[0] for item in gcb_ranges],
            "gcb_ends": [item[1] for item in gcb_ranges],
            "gcb_values": [item[2] for item in gcb_ranges],
            "ep": _range_table(data["extended_pictographic"]),
            "incb": {
                name: _range_table(ranges)
                for name, ranges in data["incb"].items()
            },
        }
    return _GRAPHEME_TABLES


def _in_ranges(codepoint, table):
    starts, ends = table
    index = bisect.bisect_right(starts, codepoint) - 1
    return index >= 0 and codepoint <= ends[index]


def _grapheme_class(character):
    codepoint = ord(character)
    if 0xAC00 <= codepoint <= 0xD7A3:
        return "LV" if (codepoint - 0xAC00) % 28 == 0 else "LVT"
    for name, ranges in (
        ("L", _HANGUL_L),
        ("V", _HANGUL_V),
        ("T", _HANGUL_T),
    ):
        if any(start <= codepoint <= end for start, end in ranges):
            return name
    tables = _grapheme_tables()
    index = bisect.bisect_right(tables["gcb_starts"], codepoint) - 1
    if index >= 0 and codepoint <= tables["gcb_ends"][index]:
        return tables["gcb_values"][index]
    return "Other"


def _is_extended_pictographic(character):
    return _in_ranges(ord(character), _grapheme_tables()["ep"])


def _indic_conjunct_break(character):
    codepoint = ord(character)
    for name, table in _grapheme_tables()["incb"].items():
        if _in_ranges(codepoint, table):
            return name
    return "None"


def _indic_conjunct_join(text, index):
    if _indic_conjunct_break(text[index]) != "Consonant":
        return False
    cursor = index - 1
    has_linker = False
    while cursor >= 0:
        value = _indic_conjunct_break(text[cursor])
        if value not in {"Extend", "Linker"}:
            break
        has_linker = has_linker or value == "Linker"
        cursor -= 1
    return (
        has_linker
        and cursor >= 0
        and _indic_conjunct_break(text[cursor]) == "Consonant"
    )


def _grapheme_join(text, index):
    previous = text[index - 1]
    current = text[index]
    previous_class = _grapheme_class(previous)
    current_class = _grapheme_class(current)
    if previous_class == "CR" and current_class == "LF":
        return True
    if previous_class in _CONTROL_CLASSES or current_class in _CONTROL_CLASSES:
        return False
    if previous_class == "L" and current_class in {"L", "V", "LV", "LVT"}:
        return True
    if previous_class in {"LV", "V"} and current_class in {"V", "T"}:
        return True
    if previous_class in {"LVT", "T"} and current_class == "T":
        return True
    if current_class in {"Extend", "ZWJ"}:
        return True
    if current_class == "SpacingMark":
        return True
    if previous_class == "Prepend":
        return True
    if _indic_conjunct_join(text, index):
        return True
    if _is_extended_pictographic(current) and previous == ZWJ:
        cursor = index - 2
        while cursor >= 0 and _grapheme_class(text[cursor]) == "Extend":
            cursor -= 1
        if cursor >= 0 and _is_extended_pictographic(text[cursor]):
            return True
    if (
        previous_class == "Regional_Indicator"
        and current_class == "Regional_Indicator"
    ):
        count = 0
        cursor = index - 1
        while cursor >= 0 and _grapheme_class(text[cursor]) == "Regional_Indicator":
            count += 1
            cursor -= 1
        if count % 2 == 1:
            return True
    return False


def split_graphemes(text):
    if not text:
        return []
    clusters = []
    start = 0
    for index in range(1, len(text)):
        if _grapheme_join(text, index):
            continue
        clusters.append(text[start:index])
        start = index
    clusters.append(text[start:])
    return clusters


def text_offsets(graphemes):
    utf8 = [0]
    utf16 = [0]
    scalar = [0]
    for grapheme in graphemes:
        utf8.append(utf8[-1] + len(grapheme.encode("utf-8")))
        utf16.append(
            utf16[-1]
            + sum(2 if ord(character) > 0xFFFF else 1 for character in grapheme)
        )
        scalar.append(scalar[-1] + len(grapheme))
    return {
        "utf8": utf8,
        "utf16": utf16,
        "unicode_scalar": scalar,
    }


def _native_slice(offsets, start, end):
    return [offsets[start], offsets[end]]


def _validate_native_offsets(report, actual, expected, context):
    report.equal(sorted(actual), sorted(expected), f"{context} offset units")
    for unit in ("utf8", "utf16", "unicode_scalar"):
        report.equal(actual[unit], expected[unit], f"{context}.{unit}")


def _validate_text_base(report, text, graphemes, native_offsets, context):
    computed = split_graphemes(text)
    report.equal(computed, graphemes, f"{context}.graphemes")
    report.equal("".join(graphemes), text, f"{context}.grapheme concatenation")
    calculated = text_offsets(computed)
    _validate_native_offsets(report, calculated, native_offsets, f"{context}.offsets")
    return computed, calculated


def _check_native_roundtrip(report, text, selection, unit, context):
    clusters = split_graphemes(text)
    offsets = text_offsets(clusters)
    for side in ("anchor", "focus"):
        offset = selection[side]
        if offset < 0 or offset > len(clusters):
            report.fail(f"{context}: {side} offset {offset} is outside the text")
            return
    native = {
        "anchor": offsets[unit][selection["anchor"]],
        "focus": offsets[unit][selection["focus"]],
    }
    reverse = {}
    for index, value in enumerate(offsets[unit]):
        reverse.setdefault(value, index)
    report.equal(
        {
            "anchor": reverse.get(native["anchor"]),
            "focus": reverse.get(native["focus"]),
        },
        selection,
        f"{context}.{unit} round trip",
    )


def _visual_reorder(levels):
    order = list(range(len(levels)))
    lowest_odd = min((level for level in levels if level % 2 == 1), default=None)
    if lowest_odd is None:
        return order
    for level in range(max(levels), lowest_odd - 1, -1):
        index = 0
        while index < len(order):
            if levels[order[index]] < level:
                index += 1
                continue
            end = index
            while end < len(order) and levels[order[end]] >= level:
                end += 1
            order[index:end] = reversed(order[index:end])
            index = end
    return order


class ImeEngine:
    def __init__(self, case):
        self.field = case["field"]
        self.text = case["initial"]["text"]
        self.selection = copy.deepcopy(case["initial"]["selection"])
        self.composition = None
        self.anchor_selection = None
        self.other_fields = {}
        self._validate_selection(self.text, self.selection)

    @staticmethod
    def _validate_selection(text, selection):
        count = len(split_graphemes(text))
        for name in ("anchor", "focus"):
            require(
                0 <= selection[name] <= count,
                f"IME {name} {selection[name]} is outside {count} clusters",
            )

    @staticmethod
    def _validate_composition(preedit, selection):
        count = len(split_graphemes(preedit))
        for name in ("anchor", "focus"):
            require(
                0 <= selection[name] <= count,
                f"IME composition {name} {selection[name]} is outside {count} clusters",
            )

    def _state(self):
        return {
            "text": self.text,
            "selection": copy.deepcopy(self.selection),
            "composition": copy.deepcopy(self.composition),
        }

    def apply(self, event):
        operation = event["op"]
        if operation == "start":
            require(self.composition is None, "IME composition already active")
            self._validate_selection(self.text, event["selection"])
            preedit = event.get("preedit", "")
            composition_selection = event.get(
                "composition_selection", {"anchor": 0, "focus": 0}
            )
            self._validate_composition(preedit, composition_selection)
            self.selection = copy.deepcopy(event["selection"])
            self.anchor_selection = copy.deepcopy(event["selection"])
            self.composition = {
                "preedit": preedit,
                "selection": copy.deepcopy(composition_selection),
            }
        elif operation == "update":
            require(self.composition is not None, "IME composition is not active")
            self._validate_composition(event["preedit"], event["composition_selection"])
            self.composition = {
                "preedit": event["preedit"],
                "selection": copy.deepcopy(event["composition_selection"]),
            }
        elif operation == "commit":
            require(self.composition is not None, "IME composition is not active")
            clusters = split_graphemes(self.text)
            start = min(
                self.anchor_selection["anchor"], self.anchor_selection["focus"]
            )
            end = max(self.anchor_selection["anchor"], self.anchor_selection["focus"])
            prefix = "".join(clusters[:start])
            insertion_end = len(prefix) + len(event["text"])
            self.text = prefix + event["text"] + "".join(clusters[end:])
            caret = 0
            cursor = 0
            for cluster in split_graphemes(self.text):
                cursor += len(cluster)
                if cursor > insertion_end:
                    break
                caret += 1
            self.selection = {"anchor": caret, "focus": caret}
            self.composition = None
            self.anchor_selection = None
        elif operation == "cancel":
            require(self.composition is not None, "IME composition is not active")
            self.selection = copy.deepcopy(self.anchor_selection)
            self.composition = None
            self.anchor_selection = None
        elif operation == "agent_set_value":
            require(event["field"] != self.field, "agent replaced the composing control")
            self.other_fields[event["field"]] = event["value"]
        else:
            raise EngineError(f"unknown IME operation {operation!r}")
        return self._state()


class FileSystem:
    def __init__(self, entries):
        self.entries = {}
        for entry in entries:
            path = posixpath.normpath(entry["path"])
            require(path.startswith("/"), f"non-absolute path {path}")
            require(path not in self.entries, f"duplicate filesystem path {path}")
            self.entries[path] = dict(entry)
        for entry in self.entries.values():
            if entry["kind"] == "symlink":
                require("target" in entry, f"symlink {entry['path']} has no target")

    def canonicalize(self, path, depth=0):
        require(depth < 32, f"symlink loop at {path}")
        require(path.startswith("/"), f"non-absolute access path {path}")
        parts = path.split("/")
        resolved = []
        for index, part in enumerate(parts):
            if part in {"", "."}:
                continue
            if part == "..":
                if resolved:
                    resolved.pop()
                continue
            candidate = posixpath.join("/", *resolved, part)
            entry = self.entries.get(candidate)
            if entry is not None and entry["kind"] == "symlink":
                rest = parts[index + 1 :]
                target = entry["target"]
                if not target.startswith("/"):
                    target = posixpath.join("/", *resolved, target)
                target = posixpath.join(target, *rest) if rest else target
                canonical, _ = self.canonicalize(target, depth + 1)
                return canonical, True
            resolved.append(part)
        return posixpath.join("/", *resolved), False

    def entry(self, canonical_path):
        return self.entries.get(posixpath.normpath(canonical_path))

    def kind(self, canonical_path):
        entry = self.entry(canonical_path)
        return entry["kind"] if entry is not None else "file"


def _path_inside(parent, child, parent_kind):
    if parent_kind == "dir":
        return child == parent or child.startswith(parent.rstrip("/") + "/")
    return child == parent


class GrantEngine:
    def __init__(self, case):
        self.fs = FileSystem(case["filesystem"])
        self.grants = {}
        self.now = 0
        self.last_result = {"ok": True, "decision": None, "reason": None}

    def _result(self, ok, decision=None, reason=None, grant=None):
        self.last_result = {
            "ok": ok,
            "decision": decision,
            "reason": reason,
        }
        if grant is not None:
            self.last_result["grant"] = grant
        return self.last_result

    def _grant_view(self, grant):
        view = {
            "domain": "fs",
            "boundary": NATIVE_UI_BOUNDARY,
            "state": grant["state"],
            "source": grant["source"],
            "path": grant["path"],
            "actions": list(grant["actions"]),
            "lifetime": grant["lifetime"],
        }
        if grant.get("parent") is not None:
            view["parent"] = grant["parent"]
        return view

    def _snapshot(self):
        return {
            "grants": {
                grant_id: self._grant_view(grant)
                for grant_id, grant in self.grants.items()
            },
            "last_result": dict(self.last_result),
        }

    def _derive_actions(self, source, scope_kind, exists, offered_action, content_kind):
        if source == "open-dialog":
            return ["read"]
        if source == "save-dialog":
            require(scope_kind != "dir", "Save dialog target is a directory")
            return ["write"]
        if source == "drag-drop":
            if offered_action == "move":
                return ["read", "write"]
            return ["read"]
        if source == "clipboard":
            require(content_kind == "file-url", "clipboard item is not a file URL")
            return ["read"]
        raise EngineError(f"cannot derive actions for source {source!r}")

    def _issue(self, event):
        grant_id = event["grant"]
        if grant_id in self.grants:
            return self._result(False, "deny", "grant_id_reused")
        if event["source"] == "clipboard" and event.get("content_kind") != "file-url":
            return self._result(False, "deny", "host_grant_missing")
        try:
            canonical, _ = self.fs.canonicalize(event["path"])
            entry = self.fs.entry(canonical)
            scope_kind = entry["kind"] if entry is not None else "file"
            if scope_kind == "symlink":
                scope_kind = "file"
            actions = self._derive_actions(
                event["source"],
                scope_kind,
                entry is not None,
                event.get("offered_action", "copy"),
                event.get("content_kind"),
            )
        except EngineError as error:
            del error
            return self._result(False, "deny", "host_grant_missing")
        if event["lifetime"] == "window" and "window" not in event:
            return self._result(False, "deny", "host_grant_missing")
        expires_at = None
        if "expires_in_ms" in event:
            expires_at = self.now + event["expires_in_ms"]
        self.grants[grant_id] = {
            "state": "active",
            "source": event["source"],
            "root": canonical,
            "path": canonical.rstrip("/") + "/**" if scope_kind == "dir" else canonical,
            "actions": actions,
            "lifetime": event["lifetime"],
            "window": event.get("window"),
            "scope_kind": scope_kind,
            "expires_at": expires_at,
            "parent": None,
        }
        return self._result(True, "allow", None, grant_id)

    def _delegate(self, event):
        parent = self.grants.get(event["parent"])
        if parent is None:
            return self._result(False, "deny", "unknown_grant")
        if parent["state"] != "active":
            return self._result(False, "deny", parent["state"])
        if not set(event["actions"]).issubset(parent["actions"]):
            return self._result(False, "deny", "delegation_escalation")
        try:
            canonical, _ = self.fs.canonicalize(event["path"])
        except EngineError:
            return self._result(False, "deny", "scope_not_granted")
        if not _path_inside(parent["root"], canonical, parent["scope_kind"]):
            return self._result(False, "deny", "delegation_escalation")
        if event["grant"] in self.grants:
            return self._result(False, "deny", "grant_id_reused")
        scope_kind = self.fs.kind(canonical)
        self.grants[event["grant"]] = {
            "state": "active",
            "source": "delegation",
            "root": canonical,
            "path": canonical.rstrip("/") + "/**" if scope_kind == "dir" else canonical,
            "actions": list(event["actions"]),
            "lifetime": parent["lifetime"],
            "window": parent["window"],
            "scope_kind": scope_kind,
            "expires_at": parent["expires_at"],
            "parent": event["parent"],
        }
        return self._result(True, "allow", None, event["grant"])

    def _access(self, event):
        grant = self.grants.get(event["grant"])
        if grant is None:
            return self._result(False, "deny", "unknown_grant")
        if event.get("domain", "fs") != "fs":
            return self._result(False, "deny", "host_grant_missing")
        if grant["state"] == "expired":
            return self._result(False, "deny", "expired")
        if grant["state"] == "revoked":
            return self._result(False, "deny", "revoked")
        if event["action"] not in grant["actions"]:
            return self._result(False, "deny", "action_not_granted")
        try:
            canonical, _ = self.fs.canonicalize(event["path"])
        except EngineError:
            return self._result(False, "deny", "scope_not_granted")
        if not _path_inside(grant["root"], canonical, grant["scope_kind"]):
            return self._result(False, "deny", "scope_not_granted")
        return self._result(True, "allow", None)

    def _revoke(self, event):
        grant = self.grants.get(event["grant"])
        if grant is None:
            return self._result(False, "deny", "unknown_grant")
        pending = [event["grant"]]
        visited = set()
        while pending:
            grant_id = pending.pop()
            if grant_id in visited:
                continue
            visited.add(grant_id)
            current = self.grants.get(grant_id)
            if current is None:
                continue
            current["state"] = "revoked"
            pending.extend(
                child_id
                for child_id, child in self.grants.items()
                if child.get("parent") == grant_id
            )
        return self._result(True, None, None)

    def _expire(self):
        for grant in self.grants.values():
            if grant["state"] != "active":
                continue
            if grant["expires_at"] is not None and grant["expires_at"] <= self.now:
                grant["state"] = "expired"

    def apply(self, event):
        operation = event["op"]
        if operation == "issue":
            result = self._issue(event)
        elif operation == "access":
            result = self._access(event)
        elif operation == "delegate":
            result = self._delegate(event)
        elif operation == "revoke":
            result = self._revoke(event)
        elif operation == "end_operation":
            for grant in self.grants.values():
                if grant["state"] == "active" and grant["lifetime"] == "operation":
                    grant["state"] = "expired"
            result = self._result(True, None, None)
        elif operation == "end_session":
            for grant in self.grants.values():
                if grant["state"] == "active":
                    grant["state"] = "expired"
            result = self._result(True, None, None)
        elif operation == "destroy_window":
            for grant in self.grants.values():
                if grant["state"] == "active" and grant["window"] == event["window"]:
                    grant["state"] = "revoked"
            result = self._result(True, None, None)
        elif operation == "advance_time":
            self.now += event["ms"]
            self._expire()
            result = self._result(True, None, None)
        else:
            raise EngineError(f"unknown grant operation {operation!r}")
        return result, self._snapshot()


class WindowEngine:
    def __init__(self, case):
        del case
        self.windows = {}
        self.ever_created = set()
        self.active = None
        self.key = None
        self.focus = {}
        self.grants = {}
        self.grant_owner = {}
        self.next_window_seq = 1
        self.last_result = {"ok": True, "error": None}

    def _result(self, ok, error=None):
        self.last_result = {"ok": ok, "error": error}
        return self.last_result

    def _snapshot(self):
        return {
            "windows": {
                window_id: window["state"]
                for window_id, window in self.windows.items()
            },
            "active": self.active,
            "key": self.key,
            "focus": dict(self.focus),
            "grants": dict(self.grants),
            "bounds": {
                window_id: list(window["bounds"])
                for window_id, window in self.windows.items()
            },
            "next_window_seq": self.next_window_seq,
            "last_result": dict(self.last_result),
        }

    def _require_window(self, window_id):
        window = self.windows.get(window_id)
        if window is None:
            self._result(False, "window_unknown")
            return None
        if window["state"] == "destroyed":
            self._result(False, "window_destroyed")
            return None
        return window

    def _deactivate_current(self):
        if self.active is not None:
            window = self.windows.get(self.active)
            if window is not None:
                if window["state"] == "active":
                    window["state"] = "inactive"
                elif window["state"] == "close_pending":
                    window["previous_state"] = "inactive"
        self.active = None
        self.key = None

    def _create(self, event):
        window_id = event["window"]
        if window_id in self.ever_created:
            return self._result(False, "window_id_reused")
        self.ever_created.add(window_id)
        self.windows[window_id] = {
            "state": "created",
            "restoration_id": event["restoration_id"],
            "bounds": [0, 0, 960, 640],
            "previous_state": None,
        }
        self.next_window_seq += 1
        return self._result(True)

    def _activate(self, window):
        self._deactivate_current()
        window["state"] = "active"
        self.active = None
        for window_id, candidate in self.windows.items():
            if candidate is window:
                self.active = window_id
                break
        self.key = self.active
        return self._result(True)

    def _simple(self, operation, window_id):
        window = self._require_window(window_id)
        if window is None:
            return
        state = window["state"]
        if operation == "show":
            if state != "created":
                return self._result(False, "invalid_transition")
            window["state"] = "shown"
        elif operation == "activate":
            if state not in {"shown", "inactive", "background"}:
                return self._result(False, "invalid_transition")
            return self._activate(window)
        elif operation == "deactivate":
            if state != "active":
                return self._result(False, "invalid_transition")
            window["state"] = "inactive"
            if self.active == window_id:
                self.active = None
                self.key = None
        elif operation == "minimize":
            if state not in {"shown", "active"}:
                return self._result(False, "invalid_transition")
            if self.active == window_id:
                self.active = None
                self.key = None
            window["state"] = "minimized"
        elif operation == "restore":
            if state != "minimized":
                return self._result(False, "invalid_transition")
            window["state"] = "shown"
        elif operation == "background":
            if state not in {"active", "inactive"}:
                return self._result(False, "invalid_transition")
            if self.active == window_id:
                self.active = None
                self.key = None
            window["state"] = "background"
        elif operation == "suspend":
            if state != "background":
                return self._result(False, "invalid_transition")
            window["state"] = "suspended"
        elif operation == "foreground":
            if state not in {"background", "suspended"}:
                return self._result(False, "invalid_transition")
            window["state"] = "inactive"
        elif operation == "resume":
            if state != "suspended":
                return self._result(False, "invalid_transition")
            window["state"] = "inactive"
        elif operation == "close_requested":
            if state in {"close_pending", "closing"}:
                return self._result(False, "invalid_transition")
            window["previous_state"] = state
            window["state"] = "close_pending"
        elif operation == "close_cancelled":
            if state != "close_pending":
                return self._result(False, "invalid_transition")
            restored = window["previous_state"]
            if restored == "active" and self.active != window_id:
                restored = "inactive"
            window["state"] = restored
            window["previous_state"] = None
        elif operation == "closing":
            if state != "close_pending":
                return self._result(False, "invalid_transition")
            window["state"] = "closing"
            window["previous_state"] = None
            if self.active == window_id:
                self.active = None
                self.key = None
        elif operation == "state_restored":
            if state != "created":
                return self._result(False, "invalid_transition")
            window["state"] = "shown"
        else:
            raise EngineError(f"unknown window operation {operation!r}")
        return self._result(True)

    def _destroy(self, event):
        window_id = event["window"]
        window = self.windows.get(window_id)
        if window is None:
            return self._result(False, "window_unknown")
        if window["state"] == "destroyed":
            return self._result(False, "already_destroyed")
        if not event["forced"] and window["state"] != "closing":
            return self._result(False, "invalid_transition")
        window["state"] = "destroyed"
        window["previous_state"] = None
        if self.active == window_id:
            self.active = None
        if self.key == window_id:
            self.key = None
        self.focus.pop(window_id, None)
        for grant_id, owner in list(self.grant_owner.items()):
            if owner == window_id and self.grants.get(grant_id) == "active":
                self.grants[grant_id] = "revoked"
        return self._result(True)

    def apply(self, event):
        operation = event["op"]
        if operation == "create":
            self._create(event)
        elif operation == "destroy":
            self._destroy(event)
        elif operation == "resize":
            window = self._require_window(event["window"])
            if window is not None:
                if window["state"] == "closing":
                    self._result(False, "invalid_transition")
                else:
                    window["bounds"] = list(event["bounds"])
                    self._result(True)
        elif operation == "focus":
            window = self._require_window(event["window"])
            if window is not None:
                if window["state"] != "active":
                    self._result(False, "window_not_active")
                else:
                    self.focus[event["window"]] = event["node"]
                    self._result(True)
        elif operation == "grant":
            window = self._require_window(event["window"])
            if window is not None:
                self.grants[event["grant"]] = "active"
                self.grant_owner[event["grant"]] = event["window"]
                self._result(True)
        elif operation in {
            "show", "activate", "deactivate", "minimize", "restore",
            "background", "suspend", "foreground", "resume",
            "close_requested", "close_cancelled", "closing", "state_restored",
        }:
            self._simple(operation, event["window"])
        else:
            raise EngineError(f"unknown window operation {operation!r}")
        return self._snapshot()


def run_focus_case(case, report, context):
    engine = FocusEngine(case)
    steps = []
    for index, event in enumerate(case["events"]):
        state = engine.apply(event)
        check_step(report, state, event["expect"], f"{context}.event[{index}]")
        steps.append(state)
    final = engine.snapshot()
    check_step(report, final, case["expect"], f"{context}.final")
    return {"steps": steps, "final": final}


def run_accessibility_case(case, report, context):
    engine = AccessibilityEngine(case)
    steps = []
    for index, event in enumerate(case["events"]):
        state = engine.apply(event)
        check_step(report, state, event["expect"], f"{context}.event[{index}]")
        steps.append(state)
    final = engine._snapshot()
    check_step(report, final, case["expect"], f"{context}.final")
    return {"steps": steps, "final": final}


def _run_grapheme_case(case, report, context):
    clusters, offsets = _validate_text_base(
        report,
        case["text"],
        case["graphemes"],
        case["native_offsets"],
        context,
    )
    report.equal(
        len(clusters),
        case["expect"]["grapheme_count"],
        f"{context}.grapheme count",
    )
    report.equal(
        offsets["utf8"][-1],
        case["expect"]["utf8_length"],
        f"{context}.utf8 length",
    )
    report.equal(
        offsets["utf16"][-1],
        case["expect"]["utf16_length"],
        f"{context}.utf16 length",
    )
    report.equal(
        offsets["unicode_scalar"][-1],
        case["expect"]["unicode_scalar_count"],
        f"{context}.scalar count",
    )
    for index, selection in enumerate(case["selections"]):
        start = selection["graphemes"]["start"]
        end = selection["graphemes"]["end"]
        require(0 <= start <= end <= len(clusters), f"{context}: invalid selection")
        expected = {
            unit: _native_slice(offsets[unit], start, end) for unit in offsets
        }
        _validate_native_offsets(
            report,
            expected,
            selection["native_offsets"],
            f"{context}.selection[{index}]",
        )
    return {
        "kind": "graphemes",
        "graphemes": clusters,
        "native_offsets": offsets,
    }


def _run_bidi_case(case, report, context):
    clusters, offsets = _validate_text_base(
        report,
        case["text"],
        case["graphemes"],
        case["native_offsets"],
        context,
    )
    levels = []
    cursor = 0
    for index, run in enumerate(case["runs"]):
        report.equal(run["start"], cursor, f"{context}.run[{index}].start")
        require(run["end"] > run["start"], f"{context}: empty bidi run")
        require(
            (run["level"] % 2 == 0 and run["direction"] == "ltr")
            or (run["level"] % 2 == 1 and run["direction"] == "rtl"),
            f"{context}: run direction disagrees with level",
        )
        levels.extend([run["level"]] * (run["end"] - run["start"]))
        cursor = run["end"]
    report.equal(cursor, len(clusters), f"{context}.run coverage")
    report.equal(_visual_reorder(levels), case["visual_order"], f"{context}.visual order")

    stops = case["caret_stops"]
    visual_indices = [stop["visual_index"] for stop in stops]
    report.equal(
        visual_indices,
        list(range(len(stops))),
        f"{context}.caret visual indices",
    )
    positions = [stop["x"] for stop in stops]
    report.check(
        positions == sorted(positions),
        f"{context}: caret stops are not ordered by visual x",
    )
    visual_edges = sorted({stop["x"] for stop in stops})
    report.check(
        len(visual_edges) >= len(clusters) + 1,
        f"{context}: not enough visual edges for grapheme rectangles",
    )
    for stop in stops:
        report.check(
            0 <= stop["logical_offset"] <= len(clusters),
            f"{context}: caret offset is outside the text",
        )
    report.check(
        {stop["logical_offset"] for stop in stops}
        == set(range(len(clusters) + 1)),
        f"{context}: not every logical boundary has a caret stop",
    )
    for index, query in enumerate(case["queries"]):
        matches = [
            stop
            for stop in stops
            if stop["logical_offset"] == query["logical_offset"]
            and stop["affinity"] == query["affinity"]
        ]
        report.equal(len(matches), 1, f"{context}.query[{index}] uniqueness")
        if matches:
            report.equal(
                {
                    "visual_index": matches[0]["visual_index"],
                    "x": matches[0]["x"],
                },
                {
                    "visual_index": query["visual_index"],
                    "x": query["x"],
                },
                f"{context}.query[{index}]",
            )

    def query_stop(query):
        return next(
            stop
            for stop in stops
            if stop["logical_offset"] == query["logical_offset"]
            and stop["affinity"] == query["affinity"]
        )

    for index, selection in enumerate(case["selections"]):
        start = selection["logical"]["start"]
        end = selection["logical"]["end"]
        require(0 <= start < end <= len(clusters), f"{context}: invalid bidi range")
        selected = set(range(start, end))
        positions = [
            position
            for position, logical in enumerate(case["visual_order"])
            if logical in selected
        ]
        spans = []
        for position in positions:
            if spans and position == spans[-1][1] + 1:
                spans[-1][1] = position
            else:
                spans.append([position, position])
        expected_rects = []
        for first, last in spans:
            require(
                last + 1 < len(visual_edges),
                f"{context}: missing caret stop for visual span",
            )
            left = visual_edges[first]
            right = visual_edges[last + 1]
            expected_rects.append(
                {
                    "line": 0,
                    "x": min(left, right),
                    "width": abs(right - left),
                }
            )
        report.equal(
            selection["rects"],
            expected_rects,
            f"{context}.selection[{index}]",
        )
    for index, move in enumerate(case["arrow_right"]):
        source = query_stop(move["from"])
        target = query_stop(move["to"])
        report.check(
            target["x"] > source["x"] and target["visual_index"] > source["visual_index"],
            f"{context}.arrow_right[{index}] does not move visually right",
        )
    logicals = [stop["logical_offset"] for stop in stops]
    non_monotonic = any(
        left > right for left, right in zip(logicals, logicals[1:])
    )
    report.equal(
        non_monotonic,
        case["expect"]["logical_to_visual_non_monotonic"],
        f"{context}.non-monotonic",
    )
    return {
        "kind": "bidi",
        "graphemes": clusters,
        "visual_order": case["visual_order"],
        "caret_stops": stops,
        "native_offsets": offsets,
    }


def _run_ime_case(case, report, context, host):
    engine = ImeEngine(case)
    unit = host["text"]["offset_unit"]
    steps = []
    initial = {
        "text": engine.text,
        "selection": copy.deepcopy(engine.selection),
        "composition": None,
    }
    _check_native_roundtrip(report, initial["text"], initial["selection"], unit, context)
    for index, event in enumerate(case["events"]):
        state = engine.apply(event)
        check_step(report, state, event["expect"], f"{context}.event[{index}]")
        _check_native_roundtrip(
            report,
            state["text"],
            state["selection"],
            unit,
            f"{context}.event[{index}]",
        )
        steps.append(state)
    final = engine._state()
    check_step(report, final, case["expect"], f"{context}.final")
    return {"steps": steps, "final": final}


def run_text_case(case, report, context, host):
    kind = case["kind"]
    if kind == "graphemes":
        return _run_grapheme_case(case, report, context)
    if kind == "bidi":
        return _run_bidi_case(case, report, context)
    if kind == "ime":
        return _run_ime_case(case, report, context, host)
    raise EngineError(f"unknown text case kind {kind!r}")


def run_grant_case(case, report, context):
    engine = GrantEngine(case)
    steps = []
    for index, event in enumerate(case["events"]):
        _, state = engine.apply(event)
        check_step(report, state, event["expect"], f"{context}.event[{index}]")
        for grant_id, grant in state["grants"].items():
            report.equal(grant["domain"], "fs", f"{context}.{grant_id}.domain")
            report.equal(
                grant["boundary"],
                NATIVE_UI_BOUNDARY,
                f"{context}.{grant_id}.boundary",
            )
            report.check(
                set(grant["actions"]).issubset(FILE_ACTIONS),
                f"{context}.{grant_id}: non-authority fs action",
            )
        steps.append(state)
    final = engine._snapshot()
    check_step(report, final, case["expect"], f"{context}.final")
    return {"steps": steps, "final": final}


def run_window_case(case, report, context):
    engine = WindowEngine(case)
    steps = []
    for index, event in enumerate(case["events"]):
        state = engine.apply(event)
        check_step(report, state, event["expect"], f"{context}.event[{index}]")
        steps.append(state)
    final = engine._snapshot()
    check_step(report, final, case["expect"], f"{context}.final")
    return {"steps": steps, "final": final}


class Verifier:
    def __init__(self):
        self.report = Report()
        self.scenarios = {}
        self.hosts = {}
        self.results = {}

    def fail(self, message):
        self.report.fail(message)

    def _load_schemas(self):
        schemas = {}
        for name in SCHEMA_FILES:
            path = SCHEMA_DIR / name
            if not path.is_file():
                self.fail(f"missing schema {path.relative_to(ROOT)}")
                continue
            try:
                schema = load_json(path)
            except EngineError as error:
                self.fail(str(error))
                continue
            for key in ("$schema", "$id", "title"):
                self.report.check(
                    key in schema,
                    f"{path.relative_to(ROOT)}: missing {key}",
                )
            schemas[name] = schema
        ids = [schema.get("$id") for schema in schemas.values()]
        self.report.equal(len(ids), len(set(ids)), "schema $id uniqueness")
        return schemas

    def _load_scenarios(self, schemas):
        for domain, (fixture_name, schema_name) in SCENARIOS.items():
            path = SCENARIO_DIR / fixture_name
            if not path.is_file():
                self.fail(f"missing scenario {path.relative_to(ROOT)}")
                continue
            try:
                scenario = load_json(path)
            except EngineError as error:
                self.fail(str(error))
                continue
            schema = schemas.get(schema_name)
            schema_errors = []
            if schema is not None:
                schema_errors = SchemaValidator(schema).validate(scenario)
                for error in schema_errors:
                    self.fail(f"{path.relative_to(ROOT)}: {error}")
            if schema_errors:
                continue
            self.scenarios[domain] = scenario
            case_ids = [case["id"] for case in scenario.get("cases", [])]
            self.report.equal(
                len(case_ids),
                len(set(case_ids)),
                f"{path.relative_to(ROOT)} case ID uniqueness",
            )
        self.report.equal(
            sorted(self.scenarios),
            sorted(SCENARIOS),
            "scenario domain coverage",
        )

    def _load_hosts(self, schemas):
        fixture_schema = schemas.get("fixture.v1.schema.json")
        for host in HOSTS:
            path = HOST_DIR / f"{host}.json"
            if not path.is_file():
                self.fail(f"missing host fixture {path.relative_to(ROOT)}")
                continue
            try:
                fixture = load_json(path)
            except EngineError as error:
                self.fail(str(error))
                continue
            if fixture_schema is not None:
                for error in SchemaValidator(fixture_schema).validate(fixture):
                    self.fail(f"{path.relative_to(ROOT)}: {error}")
            self.report.equal(fixture.get("host"), host, f"{host}: host ID")
            self.report.equal(
                fixture.get("family"),
                FAMILY_BY_HOST[host],
                f"{host}: family",
            )
            self.hosts[host] = fixture
        actual = set(self.hosts)
        self.report.equal(sorted(actual), sorted(HOSTS), "host fixture set")

    def _check_adapter_completeness(self):
        self.report.equal(
            list(FILE_ACTIONS),
            ["read", "write"],
            "core authority fs actions",
        )
        self.report.equal(
            list(AUTHORITY_DOMAINS),
            ["fs", "net", "proc", "env"],
            "core authority domains",
        )
        for host, fixture in self.hosts.items():
            roles = fixture["accessibility"]["roles"]
            self.report.equal(
                sorted(roles), sorted(ROLES), f"{host}: accessibility roles"
            )
            self.report.check(
                all(isinstance(value, str) and value for value in roles.values()),
                f"{host}: empty native accessibility role mapping",
            )
            states = fixture["accessibility"]["states"]
            self.report.equal(
                sorted(states), sorted(STATES), f"{host}: accessibility states"
            )
            actions = fixture["accessibility"]["actions"]
            self.report.equal(
                sorted(actions), sorted(ACTIONS), f"{host}: accessibility actions"
            )
            events = fixture["window_lifecycle"]["events"]
            required_events = set(COMMON_EVENTS) | set(
                FAMILY_EVENTS[fixture["family"]]
            )
            self.report.check(
                required_events.issubset(events),
                f"{host}: missing window lifecycle event mapping",
            )
            self.report.equal(
                fixture["text"]["offset_unit"],
                TEXT_OFFSET_UNIT_BY_HOST[host],
                f"{host}: native text offset unit",
            )
            for section in (
                fixture["focus"],
                fixture["accessibility"],
                fixture["text"],
                fixture["file_grants"],
                fixture["window_lifecycle"],
            ):
                for key, value in section.items():
                    if isinstance(value, str):
                        self.report.check(
                            bool(value),
                            f"{host}: empty adapter mapping {key}",
                        )

    def _check_case_coverage(self):
        for domain, scenario in self.scenarios.items():
            cases = {case["id"]: case for case in scenario["cases"]}
            for host, fixture in self.hosts.items():
                listed = fixture["cases"].get(domain, [])
                self.report.equal(
                    len(listed),
                    len(set(listed)),
                    f"{host}.{domain}: duplicate case reference",
                )
                if domain == "window-lifecycle":
                    expected = [
                        case["id"]
                        for case in scenario["cases"]
                        if host in case["hosts"]
                    ]
                else:
                    expected = list(cases)
                self.report.equal(
                    listed,
                    expected,
                    f"{host}.{domain}: case coverage",
                )
                for case_id in listed:
                    self.report.check(
                        case_id in cases,
                        f"{host}.{domain}: unknown case {case_id}",
                    )

    def _run_cases(self):
        for domain, scenario in self.scenarios.items():
            cases = {case["id"]: case for case in scenario["cases"]}
            self.results[domain] = {}
            for host, fixture in self.hosts.items():
                for case_id in fixture["cases"].get(domain, []):
                    case = cases.get(case_id)
                    if case is None:
                        continue
                    if domain == "window-lifecycle" and host not in case["hosts"]:
                        continue
                    context = f"{host}/{case_id}"
                    try:
                        if domain == "focus":
                            result = run_focus_case(case, self.report, context)
                        elif domain == "accessibility":
                            result = run_accessibility_case(case, self.report, context)
                        elif domain == "text-position":
                            result = run_text_case(
                                case, self.report, context, fixture
                            )
                        elif domain == "file-grants":
                            result = run_grant_case(case, self.report, context)
                        elif domain == "window-lifecycle":
                            result = run_window_case(case, self.report, context)
                        else:
                            raise EngineError(f"unknown domain {domain!r}")
                    except EngineError as error:
                        self.fail(f"{context}: {error}")
                        result = {"fatal": str(error)}
                    self.results[domain].setdefault(case_id, {})[host] = result

    def _check_parity(self):
        for domain, cases in self.results.items():
            for case_id, host_results in cases.items():
                if len(host_results) < 2:
                    continue
                baseline_host = next(iter(host_results))
                baseline = canonical_json(host_results[baseline_host])
                for host, result in host_results.items():
                    self.report.check(
                        canonical_json(result) == baseline,
                        f"{domain}/{case_id}: semantic parity differs between "
                        f"{baseline_host} and {host}",
                    )

    def run(self):
        schemas = self._load_schemas()
        self._load_scenarios(schemas)
        self._load_hosts(schemas)
        self._check_adapter_completeness()
        self._check_case_coverage()
        self._run_cases()
        self._check_parity()
        return self.report


def summary(report, verifier):
    case_count = sum(
        len(scenario["cases"]) for scenario in verifier.scenarios.values()
    )
    host_case_runs = sum(
        len(result)
        for domain in verifier.results.values()
        for result in domain.values()
    )
    return {
        "status": "pass" if not report.errors else "fail",
        "contract": "kova.ui.host-semantics.v1",
        "hosts": list(verifier.hosts),
        "schemas": len(SCHEMA_FILES),
        "cases": case_count,
        "host_case_runs": host_case_runs,
        "checks": report.checks,
        "failures": list(report.errors),
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--json", action="store_true", help="emit JSON results")
    parser.add_argument(
        "--verbose",
        action="store_true",
        help="list every host-case run in text output",
    )
    args = parser.parse_args(argv)
    verifier = Verifier()
    report = verifier.run()
    result = summary(report, verifier)
    if args.json:
        print(json.dumps(result, indent=2, ensure_ascii=False))
    elif report.errors:
        print(
            f"FAIL host-semantics: {len(report.errors)} failures "
            f"across {result['host_case_runs']} host-case runs",
            file=sys.stderr,
        )
        for error in report.errors:
            print(f"  - {error}", file=sys.stderr)
    else:
        if args.verbose:
            for domain, cases in verifier.results.items():
                for case_id, hosts in cases.items():
                    print(f"PASS {domain}/{case_id}: {', '.join(hosts)}")
        print(
            f"PASS host-semantics: {len(result['hosts'])} hosts, "
            f"{result['cases']} cases, {result['host_case_runs']} host-case runs, "
            f"{result['schemas']} schemas, {result['checks']} checks"
        )
    return 0 if not report.errors else 1


if __name__ == "__main__":
    raise SystemExit(main())
