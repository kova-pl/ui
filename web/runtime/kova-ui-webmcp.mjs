const string = {type: "string"}
const array = items => ({type: "array", items})
const object = (properties, required = []) => ({type: "object", properties, required})
export const WEB_MCP_SCHEMAS = {
  snapshot: object({}),
  query: object({
    text: string, kind: string, within: string, closed: {type: "boolean"},
    probe_closed: {type: "boolean"}, from: {type: "integer", minimum: 0},
  }),
  act: object({steps: array(object({ref: string, action: string, args: array({})}, ["ref", "action", "args"]))}, ["steps"]),
  commands: object({text: string}),
}
export const WEB_MCP_DESCRIPTIONS = {
  snapshot: "Read the current Kova view",
  query: "Search the Kova view by text, kind, or section",
  act: "Apply a sequence of semantic actions to the Kova view",
  commands: "Find enabled agent-accessible commands in the active focus scope",
}

export function validWebMcpSearch(op, input) {
  const props = WEB_MCP_SCHEMAS[op].properties
  return !!input && typeof input === "object" && !Array.isArray(input) && Object.entries(input).every(([k, v]) =>
    props[k]?.type === "integer" ? Number.isSafeInteger(v) && v >= 0 : typeof v === props[k]?.type)
}
