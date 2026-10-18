import { describe, expect, it } from "vitest";
import { parameterDefaults, reconcileParameterChange } from "./trainingParameterState.js";

const schema = { type:"object", additionalProperties:false, properties:{
  task:{type:"string",enum:["classify","regress"],default:"classify"},
  measure:{type:"string",enum:["accuracy","error"],default:"accuracy"},
  direction:{type:"string",enum:["gte","lte"],default:"gte"},
  rate:{type:"number",default:.001},
  source:{type:"string",oneOf:[{const:"first",title:"First source"},{const:"second",title:"Second source"}]},
}, allOf:[
  {if:{properties:{task:{const:"regress"}},required:["task"]},then:{properties:{measure:{const:"error"}}},else:{properties:{measure:{const:"accuracy"}}}},
  {if:{properties:{measure:{const:"error"}},required:["measure"]},then:{properties:{direction:{const:"lte"}}},else:{properties:{direction:{const:"gte"}}}},
] };

describe("dependent executor parameters", () => {
  it("resolves a chain of declared choices and retains an explicit source", () => {
    const before={...parameterDefaults(schema),source:"second",rate:.007};
    const next=reconcileParameterChange(schema,before,{...before,task:"regress"});
    expect(next).toMatchObject({task:"regress",measure:"error",direction:"lte",source:"second",rate:.007});
    expect(reconcileParameterChange(schema,next,{...next,task:"classify"})).toMatchObject({measure:"accuracy",direction:"gte",source:"second"});
  });
  it("does not fill a resource choice or restore a number while it is being cleared", () => {
    const before=parameterDefaults(schema);
    expect(before.source).toBeUndefined();
    const proposed={...before,rate:undefined};
    expect(reconcileParameterChange(schema,before,proposed)).toBe(proposed);
    expect(reconcileParameterChange(schema,before,{...before,task:"regress"}).source).toBeUndefined();
  });
});
