"""The handlers of the HTTP API and the route table have the same routes.

operations/routes.json is the route table. A C++ test compares the file with
the table. A handler names its routes in RouteActions."""

import json
import pathlib
import re
import sys
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
ACTIONS = re.compile(r"RouteActions<.*?>\s+\w+\{(.*?)\};", re.DOTALL)
NAME = re.compile(r'\{\s*"([a-z0-9-]+(?:\.[a-z0-9-]+)+)"')
# A read of a path field, for each variable name.
PATH = re.compile(
    r"(?:\b\w+(?:\.|->))?(?:\b\w+(?:\([^()]*\))?|[)\]])(?:\.|->)path\b"
    r"(?!\s*\()(?!\s*=[^=])")
ANSWER_FIELD = re.compile(r'"path",\s*$')
FOLDERS = ("api/src", "api/include", "control/src/auth", "control/include/naim/control/auth")
# The other uses: the code around the path -> what it does. None selects a handler.
PATH_USES = {
    "api/include/naim/api/delegation/planning_channel.h": {
        "channel_->OpenRequest(envelope, request.path)": "checks the authenticated route",
        "channel_->Reply(envelope, request.path,": "binds the reply to the request route"},
    "api/src/auth/auth_request_credentials.cpp": {
        "credentials.path = request.path": "copies the path for the access check"},
    "api/src/delegation/controller_api_client.cpp": {
        "http.path = request.path": "makes a request"},
    "api/src/http/controller_http_router.cpp": {
        "IsSessionOnlyPath(request.path)": "access check",
        "RequiredControllerServiceScope(request.method, request.path)": "access check",
        "IsTrainingOperatorPath(request.path)": "access check"},
    "api/src/http/controller_http_server.cpp": {'" path=" << request.path': "log"},
    "api/src/http/route_access.cpp": {
        'request.http().path.starts_with("/api/v1/")': "check of a path that is no route"},
    "api/src/http/routed_request.cpp": {
        "RouteTable::Instance().RoutesOf(request.path)": "finds the route",
        "RouteTable::Arguments(route->path, request.path)": "reads the arguments"},
    "api/src/interaction/managed_operations_http_service.cpp": {
        "forwarded_path = request.path": "forwards the path",
        "forwarded_path == request.path": "adds the query"},
    "api/src/knowledge/knowledge_vault_http_service.cpp": {
        "request.http().path.substr(kRoot.size())": "the forwarded rest",
        "HasExactForm(request.path)": "refuses an unclean path"},
    "api/src/mcp/mcp_operations.cpp": {
        "request.path = operation.path": "makes a request",
        "PathArguments(operation.path)": "reads the names of the arguments",
        "request.path.replace(request.path.find(token)": "writes the arguments of a tool"},
    "api/src/office/plane_office_http_service.cpp": {
        "request.http().path.substr(kPlanes.size()": "the forwarded rest"},
    "api/src/skills/skills_factory_http_service.cpp": {
        "error.what(), request.path);": "field of an answer"},
    "api/src/server/control_node.cpp": {
        '"no SkillsFactory route for " + request.path': "text of an error"},
    "control/src/auth/auth_support_service.cpp": {
        'credentials.path == "/api/v1/planes/" + plane_name + "/reflection"': "access check",
        "credentials.path != route &&": "access check",
        'credentials.path != route + "/stream"': "access check",
        'credentials.path != route + "/prepare"': "access check"},
}


def sources():
    for folder in FOLDERS:
        for path in sorted((ROOT / folder).rglob("*")):
            name = path.relative_to(ROOT).as_posix()
            if path.suffix in (".cpp", ".h") and not name.endswith("_tests.cpp"):
                yield name, path.read_text(encoding="utf-8")


def handled_names(text):
    return [name for actions in ACTIONS.findall(text) for name in NAME.findall(actions)]


def unexplained_paths(name, text):
    """The lines that use the path of a request without an entry in PATH_USES.
    The search joins lines, because a call can have more than one."""
    allowed = PATH_USES.get(name, {})
    result = []
    for match in PATH.finditer(text):
        start = text.rfind("\n", 0, match.start()) + 1
        line = text[start:text.find("\n", match.end())]
        before = re.sub(r"\s+", " ", text[max(0, match.start() - 200):match.start()])
        code = before + text[match.start():text.find("\n", match.end())]
        explained = any(found.start() <= len(before) < found.end()
                        for use in allowed for found in re.finditer(re.escape(use), code))
        if not explained and not ANSWER_FIELD.search(before):
            result.append(f"{name}:{text.count(chr(10), 0, start) + 1}: {line.strip()}")
    return result


def route_names(route):
    return set(route.get("operations", [])) | {route.get("exempt")} - {None}


def uncovered_by_name(routes, handled):
    return [route for route in routes if not route_names(route) & handled]


def uncovered(routes, handled):
    """The routes that no handler names, and that are not below a forwarded
    prefix of a handler."""
    prefixes = [route["path"].removesuffix("/{path*}") for route in routes
                if route["path"].endswith("/{path*}") and route_names(route) & handled]
    return [route for route in uncovered_by_name(routes, handled)
            if not any(route["path"].startswith(prefix + "/") for prefix in prefixes)]


class RouteHandlerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.routes = json.loads((ROOT / "operations/routes.json").read_text(encoding="utf-8"))
        cls.texts = dict(sources())
        cls.named = [name for text in cls.texts.values() for name in handled_names(text)]

    def test_each_route_has_a_handler(self):
        self.assertGreater(len(self.named), 250)
        self.assertEqual(uncovered(self.routes, set(self.named)), [])

    def test_each_handler_has_a_route(self):
        known = set().union(*map(route_names, self.routes))
        self.assertEqual(sorted(set(self.named) - known), [])

    def test_each_route_has_one_handler(self):
        """RouteActions is for handlers. A check of a route uses RouteList, so a
        check does not look like a handler."""
        self.assertEqual(sorted({name for name in self.named if self.named.count(name) > 1}), [])

    def test_the_vault_gets_each_vault_route(self):
        """contracts_file_tests keeps this list equal to the list of the service."""
        contracts = json.loads(
            (ROOT / "contracts/naim-contracts.json").read_text(encoding="utf-8"))
        parts = contracts["knowledge_vault"]["controller_parts"]
        self.assertGreater(len(parts), 10)
        root = "/api/v1/knowledge-vault/"
        lost = [route["path"] for route in uncovered_by_name(self.routes, set(self.named))
                if route["path"].startswith(root)
                and not route["path"].removeprefix(root).startswith(tuple(parts))]
        self.assertEqual(lost, [])

    def test_no_handler_compares_the_path(self):
        found = [line for name, text in self.texts.items()
                 for line in unexplained_paths(name, text)]
        self.assertEqual(found, [], "Select the route with RouteActions. If the code does not "
                                    "select a handler, add the use to PATH_USES.")

    def test_each_allowed_use_is_needed(self):
        unused = [(name, use) for name, uses in PATH_USES.items() for use in uses
                  if use not in re.sub(r"\s+", " ", self.texts[name])]
        self.assertEqual(unused, [])

    def test_the_checks_find_a_fault(self):
        source = ('static const RouteActions<A> a{{"x.read", &B::C},\n {"x.forward", true}};'
                  'static const RouteList<bool> b{{"x.lost", true}};')
        self.assertEqual(handled_names(source), ["x.read", "x.forward"])
        routes = [{"path": "/x", "operations": ["x.read"]},
                  {"path": "/x/all/{path*}", "exempt": "x.forward"},
                  {"path": "/x/all/one", "operations": ["x.one"]},
                  {"path": "/x/lost", "operations": ["x.lost"]}]
        self.assertEqual(uncovered(routes, set(handled_names(source))), [routes[3]])
        for text in ('if (request.path == "/x") {', "request.path == kRoot",
                     "kRoot == request.path",
                     "routed.http().path.starts_with(kRoot)", "ShouldHandlePath(request.path)",
                     "const std::string path = request.path;", "request->path.size()",
                     'StartsWithPath(http.path, "/x")', 'native.path == "/x"',
                     'const auto& p = request.http(); if (p.path == "/x") {',
                     '(*request).path == "/x"', 'requests[0].path == "/x"',
                     'Load(x).path == "/x"'):
            self.assertEqual(len(unexplained_paths("api/src/x.cpp", text + "\n")), 1, text)
        # An allowed use does not cover another use in the same line.
        self.assertEqual(len(unexplained_paths(
            "api/src/http/controller_http_router.cpp",
            'if (request.path == "/x" || IsSessionOnlyPath(request.path)) {\n')), 1)
        for text in ('json{{"path", request.path}}', '{"path",\n request.http().path}',
                     "read.path = kList;", "entry.path().string()"):
            self.assertEqual(unexplained_paths("api/src/x.cpp", text + "\n"), [])


if __name__ == "__main__":
    sys.exit(unittest.main())
