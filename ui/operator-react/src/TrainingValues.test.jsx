import { describe, expect, it } from "vitest";
import { parseTrainingValues } from "./TrainingValues.jsx";
describe("training parameter lists", () => {
  it("keeps zero-weight sources and rejects invalid weights", () => {
    expect(parseTrainingValues("libri=.5, ami=0", "source_weights")).toEqual({ libri: .5, ami: 0 });
    for (const value of ["ami=", "ami=-1", "ami=0", "ami=1,ami=2", "ami=1,", "ami=NaN"])
      expect(() => parseTrainingValues(value, "source_weights")).toThrow();
  });
  it("accepts calibration biases and subset names", () => {
    expect(parseTrainingValues("-2,-1,-.5,0,.5,1", "number_list")).toEqual([-2,-1,-.5,0,.5,1]);
    expect(parseTrainingValues("fleurs, vox, ami", "string_list")).toEqual(["fleurs", "vox", "ami"]);
    for (const value of ["1,1", "1,,2", "Infinity", "11"])
      expect(() => parseTrainingValues(value, "number_list")).toThrow();
    expect(parseTrainingValues("", "string_list")).toEqual([]);
  });
});
