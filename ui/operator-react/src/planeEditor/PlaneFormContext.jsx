import { createContext, useContext } from "react";

export const PlaneFormContext = createContext(null);

export function usePlaneForm() {
  const value = useContext(PlaneFormContext);
  if (!value) {
    throw new Error("usePlaneForm must be used inside PlaneV2FormBuilder");
  }
  return value;
}
