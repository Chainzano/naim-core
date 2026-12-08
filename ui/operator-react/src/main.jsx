import React from "react";
import ReactDOM from "react-dom/client";
import { BrowserRouter } from "react-router";
import App from "./App";
import { APP_BASE_PATH } from "./publicPath.js";
import "@fontsource/pt-sans/400.css";
import "@fontsource/pt-sans/700.css";
import "@fontsource/pt-sans-narrow/400.css";
import "@fontsource/pt-sans-narrow/700.css";
import "@fontsource/pt-mono/400.css";
import "./styles.css";
import "./shield.css";
import { startUiZoom } from "./uiScale.js";

startUiZoom(window);

ReactDOM.createRoot(document.getElementById("root")).render(
  <React.StrictMode>
    <BrowserRouter basename={APP_BASE_PATH || "/"}>
      <App />
    </BrowserRouter>
  </React.StrictMode>,
);
