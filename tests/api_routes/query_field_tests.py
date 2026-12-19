"""The registry has the query fields that the handlers read.

operations/routes.json has the fields of each route. A C++ test compares the
file with the registry. The client refuses a field that is not in the registry."""

import json
import re
import sys
import unittest

import route_handler_tests as handlers

METHOD = re.compile(r'\{\s*"([a-z0-9-]+(?:\.[a-z0-9-]+)+)",\s*&(?:\w+::)*(\w+)\s*\}')
DEFINITION = re.compile(r"\b(\w+)\(")
WORD = re.compile(r"\b\w+\b")
READ = re.compile(r'(?:[Ff]ind_?[Qq]uery\w*|Query(?:Uint64|Size))\(\s*[\w.()]+,\s*"(\w+)"'
                  r'|\bquery(?:_params)?(?:\.(?:find|at|contains|count)\(\s*|\[)"(\w+)"(?!\]\s*=[^=])')
# The functions that read the query of an operation, if the table of the
# handler does not name a method.
FUNCTIONS = {
    ("api/src/http/controller_http_router.cpp", "HandleRequest"): ["nodes.assignments.retry"],
    ("api/src/http/controller_http_server.cpp", "ParseSseStreamRequest"): ["events.stream"],
    ("api/src/http/controller_http_server.cpp", "ParseTelemetryStreamRequest"): [
        "system.live.stream", "system.telemetry.stream"],
    ("api/src/interaction/plane_interaction_http_service.cpp", "HandleMemory"): [
        "chat.memory.list"],
    ("api/src/interaction/plane_interaction_http_service.cpp", "HandleJobs"): [
        "planes.skills.jobs.list"],
    ("api/src/interaction/plane_interaction_http_service.cpp", "HandleSession"): [
        "chat.sessions.search"],
    ("api/src/knowledge/knowledge_vault_http_service.cpp", "Control"): ["knowledge.status"],
    ("api/src/knowledge/knowledge_vault_http_service.cpp", "CandidatesQuery"): [
        "knowledge.candidates"],
    # The service sends these requests to the Knowledge Vault.
    ("api/src/knowledge/knowledge_vault_request_reader.cpp", "From"): [
        "knowledge." + name for name in (
            "search", "context", "blocks", "block.create", "block.read", "block.update",
            "block.delete", "graph.neighborhood", "graph.overview", "route")],
    ("api/src/mcp/mcp_http.cpp", "HandleMcpRequest"): ["keys.mcp.list"],
    ("api/src/office/plane_office_stream_request.cpp", "StartAfter"): ["office.stream"],
    ("api/src/skills/plane_skill_call_http_service.cpp", "Handle"): [
        "chat.skills.package", "chat.skills.context", "chat.skills.run"],
    ("control/src/training/training_service.cpp", "ListRuns"): ["training.runs"],
    ("control/src/training/training_service.cpp", "ListJobs"): ["training.jobs.list"],
    ("control/src/training/training_service.cpp", "ReadProgress"): [
        "training.metrics", "training.logs", "training.events"],
}
# This function selects the method. It reads the fields for each method.
BEFORE_METHODS = {"api/src/bundle/bundle_http_service.cpp": "HandleRequest"}
# Fields that the registry does not have in the query.
OTHER_READS = {
    # The body has them too, and the registry names them there.
    ("api/src/host/hostd_http_service.cpp", "HandleHostStorageRole"): {"enabled", "message"},
    ("api/src/model/model_library_http_service.cpp", "JobId"): {"job_id"},
    ("api/src/plane/plane_http_service.cpp", "CreatePlane"): {"artifacts_root"},
    ("api/src/plane/plane_http_service.cpp", "ReplacePlane"): {"artifacts_root"},
    # The same, and the handler refuses a request with model_id in the query.
    ("api/src/model/model_library_http_service.cpp", "Delete"): {"model_id", "path"},
    # The route of a node agent is not an operation.
    ("api/src/host/hostd_http_service.cpp", "HandleDiskRuntimeState"): {"disk_name", "node"},
    # The access check of the vault routes.
    ("api/src/http/controller_http_router.cpp", "HandleRequest"): {"service_id"},
}


def reads(text):
    return {first or second for first, second in READ.findall(text)}


def end_of(text, start, pair):
    """The position after the bracket that closes the one at start."""
    depth = 0
    for position in range(start, len(text)):
        depth += (text[position] == pair[0]) - (text[position] == pair[1])
        if depth == 0:
            return position + 1
    return len(text)


def functions(text):
    """The name of each function in the file -> its text."""
    found = {}
    for match in DEFINITION.finditer(text):
        after = end_of(text, match.end() - 1, "()")
        body = re.compile(r"\s*(?:const)?\s*\{").match(text, after)
        if body and match[1] not in ("if", "for", "while", "switch", "catch"):
            found[match[1]] = found.get(match[1], "") + text[
                body.end() - 1:end_of(text, body.end() - 1, "{}")]
    return found


def below(method, parts):
    """The method and the functions of the same file that it uses."""
    seen, left = set(), [method]
    while left:
        name = left.pop()
        if name not in seen and name in parts:
            seen.add(name)
            left += WORD.findall(parts[name])
    return seen


def read_fields(file, text):
    """For each operation: the fields that its handler reads. An operation of a
    method that serves other operations too has the fields of all of them. The
    second result is the functions that no operation uses."""
    parts = functions(text)
    direct = {name: reads(part) - OTHER_READS.get((file, name), set())
              for name, part in parts.items()}
    first = BEFORE_METHODS.get(file)
    result, used = {}, {first}
    for actions in handlers.ACTIONS.findall(text):
        for operation, method in METHOD.findall(actions):
            names = below(method, parts) | ({first} if first else set())
            result[operation] = set().union(*(direct[name] for name in names)) - OTHER_READS.get(
                (file, method), set())
            used |= names
    for (other, name), operations in FUNCTIONS.items():
        if other == file:
            used.add(name)
            result |= {operation: direct[name] for operation in operations}
    return result, {name for name, fields in direct.items() if fields} - used


def all_read_fields(texts):
    found, unused = {}, []
    for file, text in texts.items():
        fields, functions_left = read_fields(file, text)
        for operation, names in fields.items():
            found[operation] = found.get(operation, set()) | names
        unused += [f"{file}: no operation uses {name}" for name in sorted(functions_left)]
    return found, unused


def faults(found, query, shared):
    """query: operation -> its fields. shared: the operations that use one method."""
    result = []
    for operation, known in query.items():
        read = found.get(operation, set())
        others = set().union(*(query[other] for other in shared.get(operation, [])))
        if not known <= read or not read <= known | others:
            result.append(f"{operation}: the handler reads {sorted(read)}, "
                          f"the registry has {sorted(known)}")
    return result


class QueryFieldTests(unittest.TestCase):
    maxDiff = None

    @classmethod
    def setUpClass(cls):
        routes = json.loads((handlers.ROOT / "operations/routes.json").read_text(encoding="utf-8"))
        cls.query = {operation: set(route.get("query", []))
                     for route in routes for operation in route.get("operations", [])}
        cls.texts = dict(handlers.sources())
        for name, _ in FUNCTIONS:
            cls.texts[name] = (handlers.ROOT / name).read_text(encoding="utf-8")
        cls.found, cls.unused = all_read_fields(cls.texts)
        cls.shared = {}
        for text in cls.texts.values():
            methods = {}
            for actions in handlers.ACTIONS.findall(text):
                for operation, method in METHOD.findall(actions):
                    if operation in cls.query:
                        methods.setdefault(method, []).append(operation)
            for operations in methods.values():
                cls.shared |= {operation: operations for operation in operations}

    def test_the_registry_has_the_fields_of_the_handlers(self):
        self.assertGreater(sum(map(bool, self.query.values())), 60)
        self.assertEqual(faults(self.found, self.query, self.shared), [],
                         "Change the query fields in operations/src.")
        self.assertEqual(self.unused, [], "Add the function to FUNCTIONS.")

    def test_each_wrong_field_is_a_fault(self):
        for operation, known in self.query.items():
            for changed in [known - {field} for field in known] + [known | {"other"}]:
                query = self.query | {operation: changed}
                self.assertTrue(faults(self.found, query, self.shared), (operation, changed))

    def test_each_exception_is_needed(self):
        for (file, name), fields in OTHER_READS.items():
            parts = functions(self.texts[file])
            read = set().union(*(reads(parts[part]) for part in below(name, parts)))
            self.assertLessEqual(fields, read, name)

    def test_a_new_read_is_a_fault(self):
        source = """
            static const RouteActions<Action> actions{{"x.list", &X::List}, {"x.read", &X::Read}};
            int Page(const HttpRequest& request) { return FindQueryInt(request, "page"); }
            HttpResponse X::List(const HttpRequest& request) const {
              if (request.query_params.contains("all")) { return Page(request); }
              request.query_params["written"] = request.query_params["order"];
            }
            HttpResponse X::Read(const HttpRequest&) const { return {}; }
        """
        fields = {"x.list": {"all", "page", "order"}, "x.read": set()}
        found, unused = all_read_fields({"x.cpp": source})
        self.assertEqual((found, unused), (fields, []))
        self.assertEqual(faults(found, fields, {}), [])
        self.assertTrue(faults(found, fields | {"x.read": {"page"}}, {}))
        other = 'int Other(const HttpRequest& request) { return FindQueryInt(request, "new"); }'
        self.assertEqual(all_read_fields({"x.cpp": source + other})[1],
                         ["x.cpp: no operation uses Other"])


if __name__ == "__main__":
    sys.exit(unittest.main())
