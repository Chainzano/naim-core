import React, { createContext, useContext } from "react";
import { useOperatorState } from "./useOperatorState.js";

const OperatorContext = createContext(null);

export function OperatorProvider({ children }) {
  const value = useOperatorState();
  return <OperatorContext.Provider value={value}>{children}</OperatorContext.Provider>;
}

export function useOperator() {
  const value = useContext(OperatorContext);
  if (!value) {
    throw new Error("useOperator must be used inside OperatorProvider");
  }
  return value;
}
