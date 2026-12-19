import { readFileSync } from "node:fs";

// The contracts of the NAIM library for the tests: routes, plane schema and
// templates, and the training catalogue. This is the only file outside this
// folder that the Web UI reads. NAIM_CONTRACTS_FILE selects another copy.
const file = process.env.NAIM_CONTRACTS_FILE
  || new URL("../../contracts/naim-contracts.json", import.meta.url);

export const naimContracts = JSON.parse(readFileSync(file, "utf8"));

if (naimContracts.contract_version !== 1) {
  throw new Error(`The Web UI cannot read version ${naimContracts.contract_version} of the NAIM contracts`);
}
