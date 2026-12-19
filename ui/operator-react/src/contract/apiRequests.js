// Finds the HTTP requests of the UI source and reads their method and path
// without running the components. The route contract test compares them with
// the route table of the controller.

// Takes the place of a value that the source does not tell, for example an id.
// A number, because a path function can compare it with a number.
export const ANY = "7777777777";

const REQUESTS = new Set(["fetch", "fetchJson", "EventSource"]);
// The reader does not know the arguments of these.
const UNREADABLE = new Set(["XMLHttpRequest", "WebSocket", "sendBeacon"]);
const TEXT_FUNCTIONS = new Set(["String", "encodeURIComponent", "publicPath"]);
const FUNCTIONS = new Set([
  "FunctionDeclaration", "FunctionExpression", "ArrowFunctionExpression",
]);
const MAX_VALUES = 64;
const MAX_CONDITIONS = 6;

// Each item of the first list with each item of the second list.
function combine(left, right, join) {
  return left.flatMap((head) => right.map((tail) => join(head, tail))).slice(0, MAX_VALUES);
}

export class ApiRequests {
  // sources: file name -> text. modules: file name -> loaded module, for the
  // functions that build paths. parse: text and file name -> ESTree program.
  constructor(sources, modules, parse) {
    this.sources = sources;
    this.modules = modules;
    this.programs = new Map();
    this.parents = new Map();
    this.names = new Map();
    this.calls = [];
    this.attributes = [];
    this.assignments = [];
    this.identifiers = [];
    this.active = new Set();
    // The values of the nodes for the present callers and choices.
    this.results = new Map();
    // The call that a function gets its arguments from: function -> { node, file }.
    this.callers = new Map();
    // The conditions that the reader met, and their values for this reading.
    this.conditions = new Set();
    this.choices = new Map();
    for (const [file, text] of Object.entries(sources)) {
      const program = parse(file, text);
      this.programs.set(file, program);
      this.visit(program, null, file);
    }
  }

  // [{ file, methods, path }]. An empty list of methods: the source does not
  // tell the method.
  list() {
    const result = [];
    for (const { node, file } of this.calls) {
      const name = ApiRequests.requestName(node.callee);
      // The body of fetchJson: its callers are requests.
      if (!name || (name === "fetch" && this.functionsAround(node).includes("fetchJson"))) {
        continue;
      }
      const found = new Map();
      for (const { methods, path } of this.readings(node, file)) {
        found.set(`${methods} ${path}`, { file, methods, path });
      }
      const all = [...found.values()];
      // An id that is empty until the page has data: the page sends no request then.
      const complete = all.filter(({ path }) => !/\/(\/|\?|$)/.test(path.replace("https://", "")));
      result.push(...(complete.length > 0 ? complete : all));
    }
    for (const { node, file } of this.attributes) {
      if (node.name.name === "href" || node.name.name === "src") {
        for (const path of this.attributeValues(node, file)) {
          if (path.startsWith("/api/")) {
            result.push({ file, methods: ["GET"], path });
          }
        }
      }
    }
    return result;
  }

  static requestName(callee) {
    const name = callee.type === "Identifier" ? callee.name
      : callee.type === "MemberExpression" && !callee.computed ? callee.property.name : null;
    return REQUESTS.has(name) ? name : null;
  }

  // The methods and the path of a request, for each call of the function that
  // sends it and for each value of the conditions in it. So a method stays with
  // its path.
  readings(node, file) {
    const around = this.functionAround(node);
    const name = around && this.functionName(around);
    const calls = name ? this.callsOf(name, file) : [];
    // Without a call: the parameters of a function that other code calls.
    const others = calls.length === 0 || this.goesOn(name, file) ? [null] : [];
    return [...calls, ...others].flatMap((call) => {
      const read = (choices) => {
        this.choices = choices;
        this.conditions = new Set();
        this.results = new Map();
        const methods = this.methodsOf(node.arguments[1], file);
        return this.values(node.arguments[0], file).map((path) => ({ methods, path }));
      };
      const readAll = (choices) => {
        const result = read(choices);
        const open = [...this.conditions].find((condition) => !choices.has(condition));
        return open === undefined || choices.size >= MAX_CONDITIONS ? result
          : [true, false].flatMap((value) => readAll(new Map(choices).set(open, value)));
      };
      const result = this.calledFrom(call && around, call, () => readAll(new Map()));
      this.choices = new Map();
      this.results = new Map();
      return result;
    });
  }

  // Runs an action while the parameters of a function have the values of one call.
  calledFrom(target, call, action) {
    if (!target) {
      return action();
    }
    const before = this.callers.get(target);
    const results = this.results;
    this.callers.set(target, call);
    this.results = new Map();
    const result = action();
    this.results = results;
    if (before) {
      this.callers.set(target, before);
    } else {
      this.callers.delete(target);
    }
    return result;
  }

  callsOf(name, file) {
    return !name ? []
      : this.calls.filter((call) => call.file === file && call.node.callee.name === name);
  }

  // The uses of a request function that the reader cannot follow, for example
  // another name for fetchJson.
  unreadable() {
    return this.identifiers.filter(({ node }) => {
      if (UNREADABLE.has(node.name)) {
        return true;
      }
      return REQUESTS.has(node.name) && !this.callOf(node) && !this.keepsName(node);
    }).map(({ node, file }) =>
      `${file}:${this.sources[file].slice(0, node.start).split("\n").length} ${node.name}`);
  }

  // The call of a function that an identifier names: "name()" or "props.name()".
  callOf(node) {
    const parent = this.parents.get(node);
    const callee = parent.type === "MemberExpression" && parent.property === node ? parent : node;
    const call = this.parents.get(callee);
    return (call.type === "CallExpression" || call.type === "NewExpression") &&
      call.callee === callee ? call : null;
  }

  // A use that declares a function or gives it to other code with the same name.
  keepsName(node) {
    const parent = this.parents.get(node);
    const above = this.parents.get(parent);
    switch (parent.type) {
      case "Property":
        return parent.key.name === parent.value.name;
      case "JSXExpressionContainer":
        return above.type === "JSXAttribute" && above.name.name === node.name;
      case "ImportSpecifier":
      case "ExportSpecifier":
        return (parent.imported || parent.exported).name === parent.local.name;
      case "FunctionDeclaration":
      case "FunctionExpression":
      case "ArrowFunctionExpression":
      // The dependencies of a hook.
      case "ArrayExpression":
        return true;
      default:
        return false;
    }
  }

  // Other code gets the function from this file and can call it.
  goesOn(name, file) {
    return this.identifiers.some(({ node, file: place }) =>
      place === file && node.name === name && !this.callOf(node) && this.leaves(node));
  }

  // A use that is not a declaration, a dependency of a hook or the name of a field.
  leaves(node) {
    const parent = this.parents.get(node);
    const above = this.parents.get(parent);
    switch (parent.type) {
      case "VariableDeclarator":
        return parent.id !== node || this.parents.get(above).type === "ExportNamedDeclaration";
      case "FunctionDeclaration":
        return parent.id === node && above.type.startsWith("Export");
      case "FunctionExpression":
      case "ArrowFunctionExpression":
        return parent.body === node;
      case "ArrayExpression":
        return above.type !== "CallExpression" || above.arguments[0] === parent;
      case "Property":
        return parent.value === node || parent.shorthand;
      case "MemberExpression":
        return parent.object === node || parent.computed;
      case "ImportSpecifier":
        return false;
      default:
        return true;
    }
  }

  // The texts that the uses of a function give as one of its arguments. A use
  // that the reader cannot follow gives ANY. Without a file: the uses in all
  // files. With a file, the function must not go to another component.
  valuesGivenTo({ name, index, file }) {
    const uses = this.identifiers.filter((use) =>
      use.node.name === name && (!file || use.file === file));
    return [...new Set(uses.flatMap((use) => {
      const call = this.callOf(use.node);
      if (call) {
        return this.values(call.arguments[index], use.file);
      }
      const parent = this.parents.get(use.node);
      const declared = parent.type === "VariableDeclarator" && parent.id === use.node;
      const goesOn = file && parent.type === "JSXExpressionContainer";
      return declared || (this.keepsName(use.node) && !goesOn) ? [] : [ANY];
    }))];
  }

  // The texts of the source that name an API path.
  literals() {
    const result = [];
    for (const [file, program] of this.programs) {
      this.walk(program, (node) => {
        const text = node.type === "Literal" ? node.value
          : node.type === "TemplateElement" ? node.value.cooked : null;
        if (typeof text === "string" && text.startsWith("/api/v1")) {
          result.push({ file, text });
        }
      });
    }
    return result;
  }

  visit(node, parent, file) {
    this.parents.set(node, parent);
    if (node.type === "CallExpression" || node.type === "NewExpression") {
      this.calls.push({ node, file });
    } else if (node.type === "AssignmentExpression" && node.left.type === "Identifier") {
      this.assignments.push({ node, file });
    } else if (node.type === "Identifier") {
      this.identifiers.push({ node, file });
    } else if (node.type === "JSXAttribute") {
      this.attributes.push({ node, file });
    }
    for (const child of this.children(node)) {
      this.visit(child, node, file);
    }
  }

  walk(node, check) {
    check(node);
    for (const child of this.children(node)) {
      this.walk(child, check);
    }
  }

  children(node) {
    return Object.values(node).flat().filter((value) => typeof value?.type === "string");
  }

  functionAround(node) {
    let at = node;
    while (at && !FUNCTIONS.has(at.type)) {
      at = this.parents.get(at);
    }
    return at;
  }

  functionsAround(node) {
    const result = [];
    for (let at = node; at; at = this.parents.get(at)) {
      if (FUNCTIONS.has(at.type)) {
        result.push(this.functionName(at));
      }
    }
    return result;
  }

  // The name of "function name()", "const name = () =>" and
  // "const name = useCallback(() =>".
  functionName(node) {
    if (node.id) {
      return node.id.name;
    }
    let parent = this.parents.get(node);
    if (parent?.type === "CallExpression" && parent.arguments[0] === node) {
      parent = this.parents.get(parent);
    }
    return parent?.type === "VariableDeclarator" ? parent.id.name : undefined;
  }

  // The names that a program, a block or a function declares.
  namesOf(scope) {
    if (this.names.has(scope)) {
      return this.names.get(scope);
    }
    const names = new Map();
    if (FUNCTIONS.has(scope.type)) {
      scope.params.forEach((param, index) => this.addParameter(names, scope, param, index));
    }
    for (const entry of Array.isArray(scope.body) ? scope.body : []) {
      this.addStatement(names, entry.declaration || entry);
    }
    this.names.set(scope, names);
    return names;
  }

  addParameter(names, scope, param, index) {
    const target = param.type === "AssignmentPattern" ? param.left : param;
    if (target.type === "Identifier") {
      names.set(target.name, { kind: "parameter", scope, index, initial: param.right });
    } else if (target.type === "ObjectPattern") {
      this.addProperties(names, target);
    }
  }

  addProperties(names, pattern) {
    for (const property of pattern.properties) {
      const initial = property.value?.type === "AssignmentPattern" ? property.value.right : null;
      const local = initial ? property.value.left : property.value;
      if (local?.type === "Identifier") {
        names.set(local.name, { kind: "property", name: property.key.name, initial });
      }
    }
  }

  addStatement(names, statement) {
    if (statement.type === "ImportDeclaration") {
      for (const item of statement.specifiers) {
        names.set(item.local.name, {
          kind: "import", source: statement.source.value, name: item.imported?.name,
        });
      }
    } else if (statement.type === "FunctionDeclaration") {
      names.set(statement.id.name, { kind: "function", node: statement });
    } else if (statement.type === "VariableDeclaration") {
      for (const { id, init } of statement.declarations) {
        if (id.type === "Identifier") {
          names.set(id.name, FUNCTIONS.has(init?.type)
            ? { kind: "function", node: init } : { kind: "value", node: init });
        } else if (id.type === "ObjectPattern") {
          this.addProperties(names, id);
        }
      }
    }
  }

  find(identifier) {
    for (let at = identifier; at; at = this.parents.get(at)) {
      if (at.type === "Program" || at.type === "BlockStatement" || FUNCTIONS.has(at.type)) {
        const found = this.namesOf(at).get(identifier.name);
        if (found) {
          return found;
        }
      }
    }
    return null;
  }

  imported(found, file) {
    const url = new URL(found.source, `file://${file}`).pathname;
    return this.modules[url]?.[found.name];
  }

  // The possible texts of an expression. A part that the source does not tell
  // is ANY.
  values(node, file) {
    if (!node || this.active.has(node)) {
      return [ANY];
    }
    if (!this.results.has(node)) {
      this.active.add(node);
      const result = [...new Set(this.read(node, file))].slice(0, MAX_VALUES);
      this.active.delete(node);
      this.results.set(node, result.length > 0 ? result : [ANY]);
    }
    return this.results.get(node);
  }

  // The values of a condition that this reading allows.
  branches(node, file) {
    const condition = `${file} ${this.sources[file].slice(node.test.start, node.test.end)}`;
    this.conditions.add(condition);
    const choice = this.choices.get(condition);
    return choice === undefined ? [node.consequent, node.alternate]
      : [choice ? node.consequent : node.alternate];
  }

  read(node, file) {
    switch (node.type) {
      case "Literal":
        return [String(node.value)];
      case "TemplateLiteral":
        return node.quasis.reduce((texts, quasi, index) => {
          const tail = index < node.expressions.length
            ? this.values(node.expressions[index], file) : [""];
          return combine(texts, tail, (text, end) => text + quasi.value.cooked + end);
        }, [""]);
      case "BinaryExpression":
        return node.operator !== "+" ? [ANY]
          : combine(this.values(node.left, file), this.values(node.right, file), (a, b) => a + b);
      case "ConditionalExpression":
        return this.branches(node, file).flatMap((item) => this.values(item, file));
      case "LogicalExpression":
        return [...this.values(node.left, file), ...this.values(node.right, file)];
      case "AwaitExpression":
        return this.values(node.argument, file);
      case "Identifier":
        return this.inBranch(node, this.readName(node, file));
      case "CallExpression":
        return node.callee.type === "Identifier"
          ? this.readCall(node, file) : this.readReplace(node, file);
      default:
        return [ANY];
    }
  }

  // The values that a name can have in its branch of "name === text".
  inBranch(identifier, values) {
    let result = values;
    for (let at = identifier; this.parents.get(at); at = this.parents.get(at)) {
      const { test, consequent, alternate } = this.parents.get(at);
      const equal = test?.operator === "===";
      if ((!equal && test?.operator !== "!==") || test.left.name !== identifier.name ||
          test.right.type !== "Literal" || (at !== consequent && at !== alternate)) {
        continue;
      }
      result = equal === (at === consequent)
        ? [String(test.right.value)] : result.filter((value) => value !== test.right.value);
    }
    return result;
  }

  readName(node, file) {
    const found = this.find(node);
    if (found?.kind === "value") {
      return this.readVariable(found, file);
    }
    if (found?.kind === "import") {
      const value = this.imported(found, file);
      return [typeof value === "string" ? value : ANY];
    }
    if (found?.kind === "parameter") {
      const given = this.argumentsOf(found, file).flatMap((item) => this.values(item, file));
      return this.callers.has(found.scope) || !this.goesOn(this.functionName(found.scope), file)
        ? given : [...given, ANY];
    }
    if (found?.kind === "property") {
      const initial = found.initial ? this.values(found.initial, file) : [];
      return [...initial, ...this.attributes
        .filter((item) => item.node.name.name === found.name)
        .flatMap((item) => this.attributeValues(item.node, item.file))];
    }
    return [ANY];
  }

  // The first value of a variable and the values that it gets later.
  readVariable(found, file) {
    let result = found.node ? this.values(found.node, file) : [];
    for (const { node } of this.assignments.filter((item) => item.file === file)) {
      if (this.find(node.left) !== found) {
        continue;
      }
      const next = this.values(node.right, file);
      result = [...result, ...(node.operator === "+="
        ? combine(result, next, (head, tail) => head + tail)
        : node.operator === "=" || node.operator.endsWith("||=") ? next : [ANY])];
    }
    return result;
  }

  // What the calls in the same file give for a parameter.
  argumentsOf({ scope, index, initial }, file) {
    const caller = this.callers.get(scope);
    const calls = caller ? [caller] : this.callsOf(this.functionName(scope), file);
    return calls.map(({ node }) => node.arguments[index] || initial).filter(Boolean);
  }

  attributeValues(node, file) {
    const value = node.value?.type === "JSXExpressionContainer"
      ? node.value.expression : node.value;
    return this.values(value, file);
  }

  readCall(node, file) {
    if (TEXT_FUNCTIONS.has(node.callee.name)) {
      return this.values(node.arguments[0], file);
    }
    return this.functionsOf(node.callee, file).flatMap((target) => {
      if (typeof target !== "function") {
        return this.calledFrom(target, { node, file }, () =>
          this.returnsOf(target).flatMap((item) => this.values(item, file)));
      }
      const lists = node.arguments.map((item) =>
        item.type === "ObjectExpression" ? [{}] : this.values(item, file));
      const calls = lists.reduce(
        (all, list) => combine(all, list, (head, item) => [...head, item]), [[]]);
      return calls.map((list) => String(target(...list)));
    });
  }

  // text.replace(/pattern/, "text")
  readReplace({ callee, arguments: [pattern, text] }, file) {
    if (callee.property?.name !== "replace" || !pattern?.regex || typeof text?.value !== "string") {
      return [ANY];
    }
    const expression = new RegExp(pattern.regex.pattern, pattern.regex.flags);
    return this.values(callee.object, file).map((value) => value.replace(expression, text.value));
  }

  // The functions behind a name: a loaded function of a module, or the source
  // of a function in this file. seen: the properties that the search followed.
  functionsOf(identifier, file, seen = new Set()) {
    const found = this.find(identifier);
    if (found?.kind === "function") {
      return [found.node];
    }
    if (found?.kind === "import") {
      const value = this.imported(found, file);
      return typeof value === "function" ? [value] : [];
    }
    if (found?.kind === "property" && !seen.has(found.name)) {
      seen.add(found.name);
      const result = this.attributes
        .filter((item) => item.node.name.name === found.name &&
          item.node.value?.expression?.type === "Identifier")
        .flatMap((item) => this.functionsOf(item.node.value.expression, item.file, seen));
      return [...new Set(result)];
    }
    return [];
  }

  returnsOf(target) {
    if (target.body.type !== "BlockStatement") {
      return [target.body];
    }
    const result = [];
    const collect = (node) => {
      if (node.type === "ReturnStatement" && node.argument) {
        result.push(node.argument);
      }
      for (const child of this.children(node)) {
        if (!FUNCTIONS.has(child.type)) {
          collect(child);
        }
      }
    };
    collect(target.body);
    return result;
  }

  methodsOf(node, file) {
    const methods = node ? this.namedMethods(node, file) : null;
    return methods ? [...new Set(methods)] : ["GET"];
  }

  // The methods that the options of a request name. null: no method. An empty
  // list: the source does not tell the method.
  namedMethods(node, file) {
    if (node.type === "ConditionalExpression") {
      const both = this.branches(node, file).map((item) => this.namedMethods(item, file));
      if (both.every((item) => item === null)) {
        return null;
      }
      return both.some((item) => item?.length === 0) ? [] : both.flatMap((item) => item || "GET");
    }
    if (node.type === "Identifier" && node.name === "undefined") {
      return null;
    }
    if (node.type === "CallExpression" && node.callee.type === "Identifier") {
      const results = this.functionsOf(node.callee, file)
        .filter((target) => typeof target !== "function")
        .flatMap((target) => this.returnsOf(target).map((item) =>
          this.calledFrom(target, { node, file }, () => this.namedMethods(item, file))));
      return results.length === 1 ? results[0] : [];
    }
    if (node.type !== "ObjectExpression") {
      return [];
    }
    // The last value wins.
    for (const item of [...node.properties].reverse()) {
      if (item.type === "SpreadElement") {
        const methods = this.namedMethods(item.argument, file);
        if (methods !== null) {
          return methods;
        }
      } else if (item.key.name === "method") {
        const values = this.values(item.value, file);
        return values.includes(ANY) ? [] : values;
      }
    }
    return null;
  }
}
