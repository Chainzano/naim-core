import React from "react";
import ReactDOM from "react-dom/client";
import { BrowserRouter } from "react-router";
import App from "./App";
import { APP_BASE_PATH } from "./publicPath.js";
import "./styles.css";

ReactDOM.createRoot(document.getElementById("root")).render(
  <React.StrictMode>
    <BrowserRouter basename={APP_BASE_PATH || "/"}>
      <App />
    </BrowserRouter>
  </React.StrictMode>,
);
