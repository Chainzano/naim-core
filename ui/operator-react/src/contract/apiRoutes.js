// The routes of the controller, from operations/routes.json.
export class ApiRoutes {
  // forwarded: path of a forwarding route -> the parts below it that the
  // controller sends on. A route without an entry sends each path.
  constructor(routes, forwarded = {}) {
    this.routes = routes;
    this.forwarded = forwarded;
  }

  // Each of the methods has a route for the path.
  has(methods, path) {
    const parts = path.split("?")[0].split("/");
    const found = this.routes.filter((route) => {
      const pattern = route.path.split("/");
      return ApiRoutes.matches(pattern, parts) &&
        (this.forwarded[route.path]?.includes(parts[pattern.length - 1]) ?? true);
    });
    return methods.length > 0 && methods.every((method) =>
      found.some((route) => route.method === "*" || route.method === method));
  }

  // An unknown value (ANY) is right only for a parameter of the route. It can
  // not take the place of a fixed part, for example an action.
  static matches(pattern, parts) {
    const rest = pattern.at(-1) === "{path*}";
    if (rest ? parts.length < pattern.length - 1 : parts.length !== pattern.length) {
      return false;
    }
    return pattern.slice(0, rest ? -1 : undefined).every((item, index) =>
      item === parts[index] ||
      (item.startsWith("{") && parts[index] !== ""));
  }
}
