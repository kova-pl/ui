#!/usr/bin/env python3
"""KOV-608 (UI N4): DOM/Accessibility projection, generational node identity, and immutable source provenance."""

from __future__ import annotations

import dataclasses
import threading
from typing import Any

from tools.ui_cdp_server.cdp_server import NativeCdpServer


@dataclasses.dataclass
class SourceProvenance:
    status: str  # "resolved" | "missing"
    worktree_id: str
    source_revision: str
    build_identity: str
    file: str | None = None
    line: int | None = None
    column: int | None = None

    def to_dict(self) -> dict[str, Any]:
        if self.status == "missing":
            return {
                "status": "missing",
                "worktree_id": self.worktree_id,
                "source_revision": self.source_revision,
                "build_identity": self.build_identity,
                "file": None,
                "line": None,
                "column": None,
            }
        return {
            "status": "resolved",
            "worktree_id": self.worktree_id,
            "source_revision": self.source_revision,
            "build_identity": self.build_identity,
            "file": self.file,
            "line": self.line,
            "column": self.column,
        }


@dataclasses.dataclass
class ProjectedNode:
    backend_node_id: int
    target_id: str
    template_id: str
    instance_id: str
    native_peer_id: str
    role: str
    name: str
    value: str
    enabled: bool
    focused: bool
    bounds: dict[str, float]  # x, y, width, height in logical viewport coords
    z_index: int
    provenance: SourceProvenance
    children: list[int] = dataclasses.field(default_factory=list)


class DomAxAdapter:
    """Maintains generational DOM/AX trees per target with strict handle retirement."""

    def __init__(self, worktree_id: str, source_revision: str, build_identity: str) -> None:
        self.worktree_id = worktree_id
        self.source_revision = source_revision
        self.build_identity = build_identity
        self._lock = threading.RLock()
        self._next_node_id = 1
        self._nodes: dict[int, ProjectedNode] = {}
        self._retired_ids: set[int] = set()
        self._roots_by_target: dict[str, list[int]] = {}

    def mount_node(
        self,
        target_id: str,
        template_id: str,
        instance_id: str,
        native_peer_id: str,
        role: str,
        name: str,
        bounds: dict[str, float],
        *,
        value: str = "",
        enabled: bool = True,
        focused: bool = False,
        z_index: int = 0,
        parent_id: int | None = None,
        file: str | None = None,
        line: int | None = None,
        column: int | None = None,
    ) -> int:
        with self._lock:
            nid = self._next_node_id
            self._next_node_id += 1
            prov = SourceProvenance(
                status="resolved" if file is not None else "missing",
                worktree_id=self.worktree_id,
                source_revision=self.source_revision,
                build_identity=self.build_identity,
                file=file,
                line=line if file is not None else None,
                column=column if file is not None else None,
            )
            node = ProjectedNode(
                backend_node_id=nid,
                target_id=target_id,
                template_id=template_id,
                instance_id=instance_id,
                native_peer_id=native_peer_id,
                role=role,
                name=name,
                value=value,
                enabled=enabled,
                focused=focused,
                bounds=dict(bounds),
                z_index=z_index,
                provenance=prov,
            )
            self._nodes[nid] = node
            if parent_id is not None and parent_id in self._nodes:
                self._nodes[parent_id].children.append(nid)
            else:
                self._roots_by_target.setdefault(target_id, []).append(nid)
            return nid

    def unmount_node(self, backend_node_id: int) -> None:
        with self._lock:
            node = self._nodes.pop(backend_node_id, None)
            if node is None:
                return
            self._retired_ids.add(backend_node_id)
            roots = self._roots_by_target.get(node.target_id, [])
            if backend_node_id in roots:
                roots.remove(backend_node_id)
            for other in self._nodes.values():
                if backend_node_id in other.children:
                    other.children.remove(backend_node_id)
            for child_id in list(node.children):
                self.unmount_node(child_id)

    def reorder_children(self, parent_id: int, new_order: list[int]) -> None:
        with self._lock:
            parent = self._nodes[parent_id]
            assert set(new_order) == set(parent.children)
            parent.children = list(new_order)

    def advance_revision(self, new_source_revision: str, new_build_identity: str) -> None:
        """New mounts use new revision; existing mounted/historical nodes keep their original pinned revision."""
        with self._lock:
            self.source_revision = new_source_revision
            self.build_identity = new_build_identity

    def list_target_nodes(self, target_id: str) -> list[ProjectedNode]:
        with self._lock:
            return [n for n in self._nodes.values() if n.target_id == target_id]

    def get_node(self, backend_node_id: int) -> ProjectedNode | None:
        with self._lock:
            return self._nodes.get(backend_node_id)

    def _serialize_dom_node(self, nid: int) -> dict[str, Any]:
        n = self._nodes[nid]
        return {
            "nodeId": n.backend_node_id,
            "backendNodeId": n.backend_node_id,
            "nodeType": 1,
            "nodeName": n.role.upper(),
            "localName": n.role.lower(),
            "attributes": [
                "data-template-id",
                n.template_id,
                "data-instance-id",
                n.instance_id,
                "data-native-peer",
                n.native_peer_id,
                "aria-label",
                n.name,
            ],
            "children": [self._serialize_dom_node(c) for c in n.children if c in self._nodes],
        }

    def _serialize_ax_node(self, n: ProjectedNode) -> dict[str, Any]:
        return {
            "nodeId": f"ax_{n.backend_node_id}",
            "backendDOMNodeId": n.backend_node_id,
            "role": {"type": "role", "value": n.role},
            "name": {"type": "computedString", "value": n.name},
            "value": {"type": "string", "value": n.value},
            "properties": [
                {"name": "disabled", "value": {"type": "boolean", "value": not n.enabled}},
                {"name": "focused", "value": {"type": "boolean", "value": n.focused}},
                {"name": "templateId", "value": {"type": "string", "value": n.template_id}},
                {"name": "instanceId", "value": {"type": "string", "value": n.instance_id}},
            ],
            "childIds": [f"ax_{c}" for c in n.children if c in self._nodes],
        }

    def attach_to_server(self, server: NativeCdpServer) -> None:
        def dom_get_document(params: dict[str, Any], target_id: str | None, _role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            with self._lock:
                roots = [self._serialize_dom_node(r) for r in self._roots_by_target.get(target_id, []) if r in self._nodes]
            return {
                "root": {
                    "nodeId": 0,
                    "backendNodeId": 0,
                    "nodeType": 9,
                    "nodeName": "#document",
                    "children": roots,
                }
            }

        def dom_get_box_model(params: dict[str, Any], target_id: str | None, _role: str) -> dict[str, Any]:
            bid = int(params.get("backendNodeId", params.get("nodeId", -1)))
            with self._lock:
                node = self._nodes.get(bid)
                if node is None or node.target_id != target_id:
                    return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: node {bid} retired or invalid"}}
                b = node.bounds
            x, y, w, h = b["x"], b["y"], b["width"], b["height"]
            quad = [x, y, x + w, y, x + w, y + h, x, y + h]
            return {"model": {"content": quad, "padding": quad, "border": quad, "margin": quad, "width": w, "height": h}}

        def ax_get_full_tree(params: dict[str, Any], target_id: str | None, _role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            with self._lock:
                nodes = [self._serialize_ax_node(n) for n in self._nodes.values() if n.target_id == target_id]
            return {"nodes": nodes}

        def kova_get_provenance(params: dict[str, Any], target_id: str | None, _role: str) -> dict[str, Any]:
            bid = int(params.get("backendNodeId", -1))
            with self._lock:
                node = self._nodes.get(bid)
                if node is None or node.target_id != target_id:
                    return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: node {bid} retired"}}
                return {
                    "backendNodeId": bid,
                    "templateId": node.template_id,
                    "instanceId": node.instance_id,
                    "nativePeerId": node.native_peer_id,
                    "provenance": node.provenance.to_dict(),
                }

        server.register_handler("DOM.getDocument", dom_get_document)
        server.register_handler("DOM.getBoxModel", dom_get_box_model)
        server.register_handler("Accessibility.getFullAXTree", ax_get_full_tree)
        server.register_handler("KovaDev.getNodeProvenance", kova_get_provenance)
