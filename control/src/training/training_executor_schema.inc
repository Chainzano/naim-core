R"SCHEMA({
  "$schema": "http://json-schema.org/draft-07/schema#",
  "title": "NAIM Training Executor",
  "type": "object",
  "additionalProperties": false,
  "required": [
    "schema_version",
    "id",
    "version",
    "label",
    "description",
    "image",
    "operations"
  ],
  "properties": {
    "schema_version": {
      "const": 1
    },
    "id": {
      "type": "string",
      "pattern": "^[a-z][a-z0-9_-]{0,47}$"
    },
    "version": {
      "type": "string",
      "minLength": 1,
      "maxLength": 64
    },
    "label": {
      "type": "string",
      "minLength": 1,
      "maxLength": 120
    },
    "description": {
      "type": "string",
      "minLength": 1,
      "maxLength": 2000
    },
    "image": {
      "type": "string",
      "pattern": "^[A-Za-z0-9][A-Za-z0-9._:/-]*@sha256:[a-f0-9]{64}$",
      "maxLength": 512
    },
    "families": {
      "type": "array",
      "minItems": 1,
      "uniqueItems": true,
      "items": {
        "type": "string",
        "minLength": 1,
        "maxLength": 64
      }
    },
    "operations": {
      "type": "array",
      "minItems": 1,
      "maxItems": 64,
      "items": {
        "type": "object",
        "additionalProperties": false,
        "required": [
          "id",
          "label",
          "description",
          "entrypoint",
          "inputs",
          "outputs",
          "parameters",
          "resources"
        ],
        "properties": {
          "id": {
            "type": "string",
            "pattern": "^[a-z][a-z0-9_-]{0,47}$"
          },
          "label": {
            "type": "string",
            "minLength": 1,
            "maxLength": 120
          },
          "description": {
            "type": "string",
            "minLength": 1,
            "maxLength": 2000
          },
          "entrypoint": {
            "type": "array",
            "minItems": 1,
            "maxItems": 32,
            "items": {
              "type": "string",
              "minLength": 1,
              "maxLength": 2048
            }
          },
          "check_action": {
            "type": "string",
            "enum": [
              "load",
              "evaluate"
            ]
          },
          "source_credentials": {
            "enum": [
              "node-sealed-file-v1"
            ]
          },
          "native_source_parameter": {
            "type": "string",
            "pattern": "^[A-Za-z][A-Za-z0-9_]*$"
          },
          "owned_input_views": {
            "type": "boolean",
            "description": "Prepare checked file inputs inside this assignment before starting its container."
          },
          "inputs": {
            "type": "array",
            "maxItems": 32,
            "items": {
              "$ref": "#/definitions/port"
            }
          },
          "outputs": {
            "type": "array",
            "minItems": 1,
            "maxItems": 32,
            "items": {
              "$ref": "#/definitions/port"
            }
          },
          "parameters": {
            "type": "object",
            "required": [
              "type",
              "properties"
            ],
            "properties": {
              "type": {
                "const": "object"
              },
              "properties": {
                "type": "object"
              }
            }
          },
          "resources": {
            "type": "object",
            "additionalProperties": false,
            "required": [
              "gpu",
              "min_gpu_memory_mb",
              "min_host_memory_mb",
              "min_disk_mb"
            ],
            "properties": {
              "gpu": {
                "type": "boolean"
              },
              "min_gpu_memory_mb": {
                "type": "integer",
                "minimum": 0
              },
              "min_host_memory_mb": {
                "type": "integer",
                "minimum": 0
              },
              "min_disk_mb": {
                "type": "integer",
                "minimum": 0
              },
              "training_group": {
                "type": "boolean"
              },
              "distributed": {
                "type": "boolean"
              },
              "disk_usage": {
                "type": "object",
                "additionalProperties": false,
                "properties": {
                  "temporary_bytes": {
                    "type": "integer",
                    "minimum": 0,
                    "maximum": 1125899906842624
                  },
                  "input_multiplier": {
                    "type": "number",
                    "minimum": 0,
                    "maximum": 1024
                  },
                  "model_multiplier": {
                    "type": "number",
                    "minimum": 0,
                    "maximum": 1024
                  },
                  "checkpoint_copies": {
                    "type": "integer",
                    "minimum": 0,
                    "maximum": 1024
                  },
                  "checkpoint_multiplier": {
                    "type": "number",
                    "minimum": 0,
                    "maximum": 1024
                  },
                  "complete": {
                    "type": "boolean"
                  }
                }
              }
            }
          },
          "resumable": {
            "type": "boolean"
          },
          "metrics": {
            "type": "array",
            "items": {
              "$ref": "#/definitions/metric"
            }
          },
          "category": {
            "enum": [
              "source",
              "prepare",
              "initialize",
              "train",
              "evaluate",
              "calibrate",
              "export",
              "verify",
              "environment",
              "reward"
            ]
          },
          "mounts": {
            "type": "array",
            "maxItems": 16,
            "items": {
              "type": "object",
              "additionalProperties": false,
              "required": [
                "parameter"
              ],
              "properties": {
                "parameter": {
                  "type": "string",
                  "minLength": 1
                },
                "when": {
                  "type": "object",
                  "additionalProperties": {
                    "type": [
                      "string",
                      "boolean",
                      "number"
                    ]
                  }
                }
              }
            }
          }
        }
      }
    },
    "plans": {
      "type": "array",
      "maxItems": 32,
      "items": {
        "type": "object",
        "additionalProperties": false,
        "required": [
          "id",
          "label",
          "description",
          "parameters",
          "graph"
        ],
        "properties": {
          "id": {
            "type": "string",
            "pattern": "^[a-z][a-z0-9_-]{0,47}$"
          },
          "label": {
            "type": "string",
            "minLength": 1,
            "maxLength": 120
          },
          "description": {
            "type": "string",
            "minLength": 1,
            "maxLength": 2000
          },
          "parameters": {
            "type": "object",
            "required": [
              "type",
              "properties"
            ],
            "properties": {
              "type": {
                "const": "object"
              },
              "properties": {
                "type": "object"
              }
            }
          },
          "graph": {
            "type": "object",
            "required": [
              "nodes",
              "edges"
            ],
            "properties": {
              "nodes": {
                "type": "array",
                "minItems": 1,
                "maxItems": 256
              },
              "edges": {
                "type": "array",
                "maxItems": 2048
              }
            }
          },
          "budget_hint_hours": {
            "type": "number",
            "minimum": 0
          }
        }
      }
    },
    "controller_check": {
      "type": "object",
      "additionalProperties": false,
      "required": [
        "fingerprint",
        "executor",
        "platform",
        "name",
        "nodes",
        "max_gpu_ms",
        "max_gpus"
      ],
      "properties": {
        "fingerprint": {
          "type": "string",
          "pattern": "^[a-f0-9]{64}$"
        },
        "executor": {
          "type": "string",
          "pattern": "^[a-z][a-z0-9_-]{0,47}$"
        },
        "platform": {
          "enum": [
            "linux/amd64",
            "linux/arm64"
          ]
        },
        "name": {
          "type": "string",
          "minLength": 1,
          "maxLength": 120
        },
        "nodes": {
          "type": "array",
          "maxItems": 64,
          "items": {
            "type": "object"
          }
        },
        "max_gpu_ms": {
          "type": "integer",
          "minimum": 10000
        },
        "max_gpus": {
          "type": "integer",
          "minimum": 1,
          "maximum": 64
        }
      }
    }
  },
  "definitions": {
    "port": {
      "type": "object",
      "additionalProperties": false,
      "required": [
        "key",
        "type",
        "label",
        "description"
      ],
      "properties": {
        "key": {
          "type": "string",
          "pattern": "^[a-z][a-z0-9_]{0,47}$"
        },
        "type": {
          "type": "string",
          "pattern": "^[a-z][a-z0-9_.-]{0,63}$"
        },
        "label": {
          "type": "string",
          "minLength": 1,
          "maxLength": 120
        },
        "description": {
          "type": "string",
          "minLength": 1,
          "maxLength": 1000
        },
        "required": {
          "type": "boolean"
        },
        "multiple": {
          "type": "boolean"
        },
        "accepts": {
          "type": "array",
          "minItems": 1,
          "uniqueItems": true,
          "items": {
            "type": "string"
          }
        },
        "formats": {
          "type": "array",
          "minItems": 1,
          "uniqueItems": true,
          "items": {
            "type": "string",
            "minLength": 1,
            "maxLength": 120
          }
        },
        "columns": {
          "type": "array",
          "minItems": 1,
          "uniqueItems": true,
          "items": {
            "type": "string",
            "minLength": 1,
            "maxLength": 120
          }
        },
        "splits": {
          "type": "array",
          "minItems": 1,
          "uniqueItems": true,
          "items": {
            "type": "string",
            "minLength": 1,
            "maxLength": 120
          }
        },
        "allow_skipped": {
          "type": "boolean"
        }
      }
    },
    "metric": {
      "type": "object",
      "additionalProperties": false,
      "required": [
        "key",
        "label",
        "unit",
        "direction"
      ],
      "properties": {
        "key": {
          "type": "string",
          "minLength": 1
        },
        "label": {
          "type": "string",
          "minLength": 1
        },
        "unit": {
          "type": "string"
        },
        "direction": {
          "enum": [
            "minimize",
            "maximize",
            "informational"
          ]
        }
      }
    }
  }
}
)SCHEMA"
