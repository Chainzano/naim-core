R"CATALOG({
  "schema_version": 1,
  "blocks": [
    {
      "type": "model",
      "version": 1,
      "label": "Base model",
      "description": "Select an existing model and its location.",
      "inputs": [],
      "output": "model",
      "fields": [
        {
          "key": "model_id",
          "label": "Model",
          "type": "model",
          "default": "",
          "help": "Select a model or a completed speech reader. The encoder and trained reader are resolved separately on the execution node."
        },
        {
          "key": "model_path",
          "label": "Model directory",
          "type": "string",
          "default": "",
          "help": "Use the directory reported by the selected model location. Change it only for an existing local model."
        }
      ]
    },
    {
      "type": "checkpoint",
      "version": 1,
      "label": "Restore speech checkpoint",
      "description": "Prepare a saved frozen-reader checkpoint for development calibration.",
      "inputs": [],
      "output": "model",
      "fields": [
        {
          "key": "source_job_id",
          "label": "Training action",
          "type": "checkpoint_job",
          "default": "",
          "help": "Select a finished speech reader action with saved checkpoints. Bounded training actions are included."
        },
        {
          "key": "checkpoint_step",
          "label": "Saved step",
          "type": "number",
          "default": 0,
          "min": 1,
          "help": "Select a saved optimization step. The restored reader must pass development calibration before publication."
        },
        {
          "key": "node_name",
          "label": "Execution node",
          "type": "node",
          "default": "",
          "help": "Use the node that holds the selected checkpoint. The training action selects it automatically."
        },
        {
          "key": "max_minutes",
          "label": "Time limit · minutes",
          "type": "number",
          "default": 10,
          "min": 0.01,
          "max": 10080,
          "help": "Maximum time to check and copy checkpoint files. This action allocates no GPU."
        }
      ]
    },
    {
      "type": "dataset",
      "version": 1,
      "label": "Dataset version",
      "description": "Select a completed, verified dataset version.",
      "inputs": [],
      "output": "dataset",
      "fields": [
        {
          "key": "job_id",
          "label": "Prepared dataset",
          "type": "dataset",
          "default": "",
          "help": "Select a successful preparation job. NAIM uses its immutable version and checksums from the storage node."
        }
      ]
    },
    {
      "type": "prepare",
      "version": 1,
      "label": "Prepare dataset",
      "description": "Download and check a speech dataset on storage.",
      "inputs": [
        {
          "key": "after",
          "type": "report",
          "required": false,
          "description": "Wait for this report or quality condition before starting. An unselected condition branch skips this action.",
          "label": "Start after"
        }
      ],
      "output": "dataset",
      "fields": [
        {
          "key": "node_name",
          "label": "Execution node",
          "type": "node",
          "default": "",
          "help": "The connected node that performs this action. Select a node with the required files and GPU memory."
        },
        {
          "key": "repository",
          "label": "Dataset repository",
          "type": "string",
          "default": "",
          "help": "Hugging Face dataset repository. Files are downloaded on the selected storage node."
        },
        {
          "key": "version",
          "label": "Output version",
          "type": "string",
          "default": "",
          "help": "A distinct name for this prepared version. Existing versions must not be overwritten."
        },
        {
          "key": "train_split",
          "label": "Training file prefix",
          "type": "string",
          "default": "train",
          "help": "Parquet file prefix within the repository, for example data/train-. Use separate prefixes for each split."
        },
        {
          "key": "validation_split",
          "label": "Validation file prefix",
          "type": "string",
          "default": "validation",
          "help": "Parquet file prefix within the repository, for example data/train-. Use separate prefixes for each split."
        },
        {
          "key": "test_split",
          "label": "Test file prefix",
          "type": "string",
          "default": "test",
          "help": "Parquet file prefix within the repository, for example data/train-. Use separate prefixes for each split."
        },
        {
          "key": "max_minutes",
          "label": "Time limit · minutes",
          "type": "number",
          "default": 60,
          "help": "Maximum wall time in minutes after compute starts. Work can finish earlier. Two GPUs for 60 minutes use 2 GPU-hours.",
          "min": 0.01,
          "max": 10080
        },
        {
          "key": "revision",
          "label": "Source revision",
          "type": "string",
          "default": "",
          "help": "Pin an immutable Hugging Face commit revision so the input can be reproduced."
        },
        {
          "key": "language",
          "label": "Language",
          "type": "string",
          "default": "en",
          "help": "Language code of this dataset."
        },
        {
          "key": "audio_column",
          "label": "Audio column",
          "type": "string",
          "default": "audio",
          "help": "Parquet column containing encoded audio."
        },
        {
          "key": "text_column",
          "label": "Transcript column",
          "type": "string",
          "default": "text",
          "help": "Column containing the reference transcript."
        },
        {
          "key": "id_column",
          "label": "Recording ID column",
          "type": "string",
          "default": "id",
          "help": "Column with a stable recording ID. Leave blank to use the pinned source filename and row number. Audio and transcript overlap checks still apply."
        },
        {
          "key": "speaker_column",
          "label": "Speaker column",
          "type": "string",
          "default": "speaker_id",
          "help": "Column with the real speaker ID. Leave blank if the source has no speaker IDs. The report then states that speaker overlap could not be checked."
        },
        {
          "key": "max_train_hours",
          "label": "Maximum training audio hours",
          "type": "number",
          "default": 0,
          "help": "Use zero to keep all training audio. A positive value selects a stable sample and preserves the official development and test sets.",
          "min": 0,
          "max": 100000
        },
        {
          "key": "sample_seed",
          "label": "Audio sample seed",
          "type": "number",
          "default": 42,
          "help": "The same seed and source version select the same recordings.",
          "min": 0,
          "max": 2147483647
        },
        {
          "key": "duration_start_column",
          "label": "Segment start column",
          "type": "string",
          "default": "",
          "help": "Set this column when the source stores segment start times. Leave blank for complete recordings.",
          "advanced": true
        },
        {
          "key": "duration_end_column",
          "label": "Segment end column",
          "type": "string",
          "default": "",
          "help": "Set this column with the segment start column to select audio by duration before download.",
          "advanced": true
        },
        {
          "key": "source_card_revision",
          "label": "Source card revision",
          "type": "string",
          "default": "",
          "help": "Pinned revision for the dataset card when Parquet files use a separate revision. Leave blank to use the data revision.",
          "advanced": true
        },
        {
          "key": "subset_prefix",
          "label": "Evaluation group prefix",
          "type": "string",
          "default": "",
          "help": "Add a distinct prefix to train, validation and test group names. This keeps source measurements separate when datasets are combined."
        }
      ]
    },
    {
      "type": "prepare_text",
      "version": 1,
      "label": "Prepare text dataset",
      "description": "Download and check text or conversation data on storage.",
      "inputs": [
        {
          "key": "after",
          "type": "report",
          "required": false,
          "description": "Wait for this report or quality condition before starting. An unselected condition branch skips this action.",
          "label": "Start after"
        }
      ],
      "output": "dataset",
      "fields": [
        {
          "key": "node_name",
          "label": "Execution node",
          "type": "node",
          "default": "",
          "help": "The connected node that performs this action. Select a node with the required files and GPU memory."
        },
        {
          "key": "repository",
          "label": "Dataset repository",
          "type": "string",
          "default": "",
          "help": "Hugging Face dataset repository. Files are downloaded on the selected storage node."
        },
        {
          "key": "version",
          "label": "Output version",
          "type": "string",
          "default": "",
          "help": "A distinct name for this prepared version. Existing versions must not be overwritten."
        },
        {
          "key": "train_split",
          "label": "Training split",
          "type": "string",
          "default": "train",
          "help": "The source dataset split name. Training, validation and test must use separate splits."
        },
        {
          "key": "validation_split",
          "label": "Validation split",
          "type": "string",
          "default": "validation",
          "help": "The source dataset split name. Training, validation and test must use separate splits."
        },
        {
          "key": "test_split",
          "label": "Test split",
          "type": "string",
          "default": "test",
          "help": "The source dataset split name. Training, validation and test must use separate splits."
        },
        {
          "key": "max_minutes",
          "label": "Time limit · minutes",
          "type": "number",
          "default": 60,
          "help": "Maximum wall time in minutes after compute starts. Work can finish earlier. Two GPUs for 60 minutes use 2 GPU-hours.",
          "min": 0.01,
          "max": 10080
        },
        {
          "key": "revision",
          "label": "Source revision",
          "type": "string",
          "default": "",
          "help": "Pin an immutable Hugging Face commit revision so the input can be reproduced."
        },
        {
          "key": "configuration",
          "label": "Dataset configuration",
          "type": "string",
          "default": "",
          "help": "Optional configuration published by this dataset."
        },
        {
          "key": "dataset_format",
          "label": "Data format",
          "type": "select",
          "default": "json",
          "options": [
            [
              "json",
              "Plain text"
            ],
            [
              "chat_messages",
              "Conversation messages"
            ]
          ],
          "help": "Plain text uses a text column. Conversation messages use a list of role/content records."
        },
        {
          "key": "text_column",
          "label": "Text or messages column",
          "type": "string",
          "default": "text",
          "help": "Column that contains the training text or the role/content messages."
        }
      ]
    },
    {
      "type": "sample",
      "version": 1,
      "label": "Sample dataset",
      "description": "Create a small version for a bounded training check.",
      "inputs": [
        {
          "key": "dataset",
          "type": "dataset",
          "required": true,
          "label": "Source dataset",
          "description": "Select the checked dataset version from which this action takes samples."
        },
        {
          "key": "after",
          "type": "report",
          "required": false,
          "label": "Start after",
          "description": "Wait until this result is complete. A quality condition can skip this action when it selects another branch."
        }
      ],
      "output": "dataset",
      "fields": [
        {
          "key": "node_name",
          "label": "Execution node",
          "type": "node",
          "default": "",
          "help": "The connected node that performs this action. Select a node with the required files and GPU memory."
        },
        {
          "key": "version",
          "label": "Subset version",
          "type": "string",
          "default": "",
          "help": "A name for the new subset. The original dataset stays at its saved version."
        },
        {
          "key": "max_rows_per_split",
          "label": "Records per split",
          "type": "number",
          "min": 1,
          "default": 100,
          "help": "Maximum number of records copied from each existing train, validation and test split. Use a small subset to check the training process."
        },
        {
          "key": "max_minutes",
          "label": "Time limit · minutes",
          "type": "number",
          "default": 60,
          "help": "Maximum wall time in minutes after compute starts. Work can finish earlier. Two GPUs for 60 minutes use 2 GPU-hours.",
          "min": 0.01,
          "max": 10080
        }
      ]
    },
    {
      "type": "mix",
      "version": 1,
      "label": "Mix datasets",
      "description": "Combine verified source versions with sampling weights.",
      "inputs": [
        {
          "key": "source_a",
          "type": "dataset",
          "required": true,
          "label": "First dataset",
          "description": "Use this checked dataset version as the first source in the combined data."
        },
        {
          "key": "source_b",
          "type": "dataset",
          "required": true,
          "label": "Second dataset",
          "description": "Use this checked dataset version as the second source in the combined data."
        },
        {
          "key": "after",
          "type": "report",
          "required": false,
          "description": "Wait for this report or quality condition before starting. An unselected condition branch skips this action.",
          "label": "Start after"
        }
      ],
      "output": "dataset",
      "fields": [
        {
          "key": "node_name",
          "label": "Execution node",
          "type": "node",
          "default": "",
          "help": "The connected node that performs this action. Select a node with the required files and GPU memory."
        },
        {
          "key": "version",
          "label": "Mixture version",
          "type": "string",
          "default": "",
          "help": "Name of the new mixture. Source recordings stay in their original versions."
        },
        {
          "key": "weight_a",
          "label": "First source weight",
          "type": "number",
          "default": 0.5,
          "help": "Relative share of examples from the first source. Equal weights give equal shares.",
          "min": 0.001
        },
        {
          "key": "weight_b",
          "label": "Second source weight",
          "type": "number",
          "default": 0.5,
          "help": "Relative share of examples from the second source. Weights are normalized together.",
          "min": 0.001
        },
        {
          "key": "max_minutes",
          "label": "Time limit · minutes",
          "type": "number",
          "default": 60,
          "help": "Maximum wall time in minutes after compute starts. Work can finish earlier. Two GPUs for 60 minutes use 2 GPU-hours.",
          "min": 0.01,
          "max": 10080
        },
        {
          "key": "source_a_name",
          "label": "First source name",
          "type": "string",
          "default": "source_a",
          "help": "A stable name for a single source. Existing mixtures keep their original source names."
        },
        {
          "key": "source_b_name",
          "label": "Second source name",
          "type": "string",
          "default": "source_b",
          "help": "A stable name for a single source. Existing mixtures keep their original source names."
        },
        {
          "key": "vocabulary_policy",
          "label": "Word dictionary",
          "type": "select",
          "default": "preserve",
          "options": [
            [
              "preserve",
              "Keep first source dictionary"
            ],
            [
              "extend",
              "Add training words and language vocabulary"
            ]
          ],
          "help": "Keep all existing word IDs. Extension adds words from training data and the selected independent word lists. Development and test transcripts do not create dictionary entries."
        },
        {
          "key": "vocabulary_languages",
          "label": "Independent vocabulary languages",
          "type": "string_list",
          "default": [],
          "help": "Language codes for wordfreq word lists, for example ru. Used only when extending the dictionary."
        },
        {
          "key": "vocabulary_max_additions",
          "label": "Maximum new words",
          "type": "number",
          "default": 100000,
          "min": 1,
          "max": 500000,
          "help": "Maximum added entries. Training words come first. A larger dictionary increases reader memory and decoding work."
        }
      ]
    },
    {
      "type": "verify",
      "version": 1,
      "label": "Prepare inputs",
      "description": "Transfer and verify input files before GPU allocation.",
      "inputs": [
        {
          "key": "dataset",
          "type": "dataset",
          "required": true,
          "label": "Prepared dataset",
          "description": "Select a checked dataset version. The action settings choose its training, development or test split."
        },
        {
          "key": "features",
          "type": "features",
          "required": false,
          "label": "Cached audio features",
          "description": "Verify the cached files before GPU allocation. Training then checks that they match its encoder and vocabulary."
        },
        {
          "key": "after",
          "type": "report",
          "required": false,
          "description": "Wait for this report or quality condition before starting. An unselected condition branch skips this action.",
          "label": "Start after"
        }
      ],
      "output": "dataset",
      "fields": [
        {
          "key": "node_name",
          "label": "Execution node",
          "type": "node",
          "default": "",
          "help": "The connected node that performs this action. Select a node with the required files and GPU memory."
        },
        {
          "key": "max_minutes",
          "label": "Time limit · minutes",
          "type": "number",
          "default": 60,
          "help": "Maximum wall time in minutes after compute starts. Work can finish earlier. Two GPUs for 60 minutes use 2 GPU-hours.",
          "min": 0.01,
          "max": 10080
        }
      ]
    },
    {
      "type": "cache",
      "version": 1,
      "label": "Build feature cache",
      "description": "Compute reusable speech features with CUDA.",
      "inputs": [
        {
          "key": "model",
          "type": "model",
          "required": true,
          "label": "Audio encoder",
          "description": "Extract fixed audio features with this model. Training can reuse them while the encoder stays frozen."
        },
        {
          "key": "dataset",
          "type": "dataset",
          "required": true,
          "label": "Prepared dataset",
          "description": "Select a checked dataset version. The action settings choose its training, development or test split."
        },
        {
          "key": "after",
          "type": "report",
          "required": false,
          "description": "Wait for this report or quality condition before starting. An unselected condition branch skips this action.",
          "label": "Start after"
        }
      ],
      "output": "features",
      "fields": [
        {
          "key": "reuse_job_id",
          "label": "Reuse completed cache",
          "type": "feature_cache",
          "default": "",
          "help": "Reuse a completed cache with the same model, dataset, feature layer and node. Historical GPU time is shown in its source run and is not charged again. Leave empty to build a new cache."
        },
        {
          "key": "node_name",
          "label": "Execution node",
          "type": "node",
          "default": "",
          "help": "The connected node that performs this action. Select a node with the required files and GPU memory."
        },
        {
          "key": "gpu_ids",
          "label": "GPUs",
          "type": "gpus",
          "default": [],
          "help": "Select explicit GPUs. Every selected GPU holds a model replica. Select devices with enough free memory; other devices stay outside this job.",
          "when_empty": "reuse_job_id"
        },
        {
          "key": "max_minutes",
          "label": "Time limit · minutes",
          "type": "number",
          "default": 60,
          "help": "Maximum wall time in minutes after compute starts. Work can finish earlier. Two GPUs for 60 minutes use 2 GPU-hours.",
          "min": 0.01,
          "max": 10080,
          "when_empty": "reuse_job_id"
        },
        {
          "key": "audio_feature_layer",
          "label": "Audio feature layer",
          "type": "select",
          "default": "last_audio_layer",
          "help": "Choose features before projection or projected features. Cache and reader must use the same setting.",
          "options": [
            [
              "last_audio_layer",
              "Before projection"
            ],
            [
              "projected",
              "Projected"
            ]
          ]
        },
        {
          "key": "feature_sources",
          "label": "Sources to cache",
          "type": "string_list",
          "default": [],
          "help": "Source names separated by commas. Leave empty to cache all sources. Use this to add one new source and retain existing caches."
        },
        {
          "key": "decoder",
          "label": "Speech decoder",
          "type": "select",
          "default": "subword",
          "help": "Word embeddings use a fixed word dictionary. Subword CTC learns a token vocabulary.",
          "options": [
            [
              "word_embeddings",
              "Fixed word embeddings"
            ],
            [
              "subword",
              "Subword CTC"
            ]
          ]
        }
      ]
    },
    {
      "type": "train",
      "version": 1,
      "label": "Train model",
      "description": "Train weights or an adapter from the selected data.",
      "inputs": [
        {
          "key": "model",
          "type": "model",
          "required": true,
          "label": "Starting model",
          "description": "Use these weights as the starting point for training."
        },
        {
          "key": "dataset",
          "type": "dataset",
          "required": true,
          "label": "Prepared dataset",
          "description": "Use this data for training and development. Keep the final held-out check in a separate evaluation action."
        },
        {
          "key": "features",
          "type": "features",
          "required": false,
          "label": "Cached audio features",
          "description": "Reuse features from a compatible frozen audio encoder. Training checks the encoder, audio layer and vocabulary."
        },
        {
          "key": "parameters",
          "type": "parameters",
          "required": false,
          "description": "Bounded search values for the declared numeric training fields.",
          "label": "Suggested parameters"
        },
        {
          "key": "after",
          "type": "report",
          "required": false,
          "description": "Wait for this report or quality condition before starting. An unselected condition branch skips this action.",
          "label": "Start after"
        }
      ],
      "output": "model",
      "fields": [
        {
          "key": "node_name",
          "label": "Execution node",
          "type": "node",
          "default": "",
          "help": "The connected node that performs this action. Select a node with the required files and GPU memory."
        },
        {
          "key": "method",
          "label": "Training method",
          "type": "select",
          "default": "sft_lora",
          "help": "LoRA trains a small adapter. QLoRA also loads the base model in 4-bit form. Speech methods train a reader or audio adapter.",
          "options": [
            [
              "sft_lora",
              "LoRA"
            ],
            [
              "sft_qlora",
              "QLoRA"
            ],
            [
              "ctc_head",
              "Speech reader"
            ],
            [
              "ctc_lora",
              "Speech LoRA"
            ]
          ]
        },
        {
          "key": "gpu_ids",
          "label": "GPUs",
          "type": "gpus",
          "default": [],
          "help": "Select explicit GPUs. Every selected GPU holds a model replica. Select devices with enough free memory; other devices stay outside this job."
        },
        {
          "key": "lora_peer_node",
          "label": "Second LoRA node",
          "type": "node",
          "optional": true,
          "default": "",
          "help": "Leave empty to train on one node. For paired LoRA, configure both worker profiles and mirror the verified model and prepared dataset at the same paths."
        },
        {
          "key": "lora_peer_gpu",
          "label": "Second LoRA GPU",
          "type": "string",
          "default": "0",
          "help": "Select one device reported by the second node."
        },
        {
          "key": "max_minutes",
          "label": "Time limit · minutes",
          "type": "number",
          "default": 60,
          "help": "Maximum wall time in minutes after compute starts. Work can finish earlier. Two GPUs for 60 minutes use 2 GPU-hours.",
          "min": 0.01,
          "max": 10080
        },
        {
          "key": "learning_rate",
          "label": "Learning rate",
          "type": "number",
          "default": 0.0002,
          "help": "Size of each weight update. A high value can make learning unstable; a low value can make it slow.",
          "min": 1e-09,
          "max": 1
        },
        {
          "key": "min_free_disk_gib",
          "label": "Minimum free storage · GiB",
          "type": "number",
          "default": 0,
          "min": 0,
          "max": 1048576,
          "advanced": true,
          "help": "Minimum unused disk space before training starts. Use 0 to keep the selected reader's saved limit, or the worker default if none is saved. A positive value replaces that limit. This does not reserve space. Allow room for outputs and checkpoints."
        },
        {
          "key": "num_train_epochs",
          "label": "Epochs",
          "type": "number",
          "default": 1,
          "help": "Maximum passes through the training data. Duration and early stopping can end work sooner.",
          "min": 0.01
        },
        {
          "key": "max_steps",
          "label": "Maximum steps",
          "type": "number",
          "default": -1,
          "help": "Maximum weight updates. Use -1 to use the epoch limit instead.",
          "min": -1
        },
        {
          "key": "save_steps",
          "label": "Checkpoint interval",
          "type": "number",
          "default": 100,
          "help": "Save training state after this many updates. Frequent saves use more disk and time.",
          "min": 1
        },
        {
          "key": "recovery_save_steps",
          "label": "Recovery checkpoint interval",
          "type": "number",
          "default": 1000,
          "help": "Save recovery state after this many weight updates, even between quality checks. Keeps the latest checkpoints within the save limit. Does not add reader candidates or quality checks.",
          "min": 1,
          "when": {
            "method": ["ctc_head", "ctc_lora", "ctc_partial_encoder"]
          }
        },
        {
          "key": "early_stopping_patience",
          "label": "Early stopping patience",
          "type": "number",
          "default": 10,
          "help": "Stop after this many checks without enough quality improvement. Applies when the selected method supports validation. Zero disables early stopping.",
          "min": 0
        },
        {
          "key": "reader_layers",
          "label": "Speech reader layers",
          "type": "number",
          "default": 12,
          "help": "Number of speech reader layers. More layers can increase capacity, memory use and compute time.",
          "min": 0,
          "max": 48,
          "when": {
            "method": [
              "ctc_head",
              "ctc_lora"
            ]
          }
        },
        {
          "key": "lora_r",
          "label": "LoRA rank",
          "type": "number",
          "default": 16,
          "help": "Adapter capacity for LoRA methods. Higher rank uses more memory and can learn more detail.",
          "min": 1,
          "max": 256,
          "when": {
            "method": [
              "sft_lora",
              "sft_qlora",
              "ctc_lora"
            ]
          }
        },
        {
          "key": "decoder",
          "label": "Speech decoder",
          "type": "select",
          "default": "subword",
          "help": "Word embeddings use a fixed word dictionary. Subword CTC learns a token vocabulary.",
          "advanced": true,
          "when": {
            "method": [
              "ctc_head",
              "ctc_lora"
            ]
          },
          "options": [
            [
              "word_embeddings",
              "Fixed word embeddings"
            ],
            [
              "subword",
              "Subword CTC"
            ]
          ]
        },
        {
          "key": "reader_hidden_size",
          "label": "Reader width",
          "type": "number",
          "default": 768,
          "help": "Hidden width of the speech reader. It must be divisible by the attention head count.",
          "advanced": true,
          "when": {
            "method": [
              "ctc_head",
              "ctc_lora"
            ]
          },
          "min": 1
        },
        {
          "key": "reader_attention_heads",
          "label": "Attention heads",
          "type": "number",
          "default": 12,
          "help": "Number of attention heads within each reader layer.",
          "advanced": true,
          "when": {
            "method": [
              "ctc_head",
              "ctc_lora"
            ]
          },
          "min": 1
        },
        {
          "key": "reader_intermediate_size",
          "label": "Intermediate width",
          "type": "number",
          "default": 3072,
          "help": "Width inside each speech reader layer.",
          "advanced": true,
          "when": {
            "method": [
              "ctc_head",
              "ctc_lora"
            ]
          },
          "min": 1
        },
        {
          "key": "per_device_train_batch_size",
          "label": "Examples per GPU",
          "type": "number",
          "default": 1,
          "help": "Examples processed together on each GPU. Larger batches need more memory.",
          "advanced": true,
          "min": 1
        },
        {
          "key": "gradient_accumulation_steps",
          "label": "Accumulate updates",
          "type": "number",
          "default": 8,
          "help": "Combine this many batches before updating the weights.",
          "advanced": true,
          "min": 1
        },
        {
          "key": "logging_steps",
          "label": "Progress interval",
          "type": "number",
          "default": 1,
          "help": "Report metrics after this many weight updates.",
          "advanced": true,
          "min": 1
        },
        {
          "key": "seed",
          "label": "Random seed",
          "type": "number",
          "default": 42,
          "help": "A fixed seed makes repeated experiments easier to compare.",
          "advanced": true,
          "min": 0
        },
        {
          "key": "audio_feature_layer",
          "label": "Audio feature layer",
          "type": "select",
          "default": "last_audio_layer",
          "help": "Use the same feature layer as the initial reader and cache.",
          "advanced": true,
          "options": [
            [
              "last_audio_layer",
              "Before projection"
            ],
            [
              "projected",
              "Projected"
            ]
          ]
        },
        {
          "key": "checkpoint_selection",
          "label": "Checkpoint selection",
          "type": "select",
          "default": "strict",
          "options": [
            [
              "strict",
              "Apply quality limits during training"
            ],
            [
              "post_calibration",
              "Keep the best reader for calibration"
            ]
          ],
          "help": "For a calibrated workflow, keep the best measured reader first, then apply quality limits after calibration. A reader that still needs calibration cannot be published.",
          "when": {
            "method": [
              "ctc_head"
            ]
          }
        },
        {
          "key": "selection_metric",
          "label": "Selection metric",
          "type": "string",
          "default": "wer",
          "help": "Development metric used to select the best checkpoint. For a source mixture use fleurs_wer or wer.",
          "advanced": true
        },
        {
          "key": "early_stopping_threshold",
          "label": "Minimum WER improvement",
          "type": "number",
          "default": 0.001,
          "help": "Minimum absolute improvement between development checks. Test results never select a checkpoint.",
          "advanced": true,
          "min": 0
        },
        {
          "key": "lr_scheduler_type",
          "label": "Learning rate schedule",
          "type": "select",
          "default": "linear",
          "help": "How the update size changes during training.",
          "advanced": true,
          "options": [
            [
              "linear",
              "Linear decay"
            ],
            [
              "cosine",
              "Cosine decay"
            ],
            [
              "constant",
              "Constant"
            ],
            [
              "reduce_lr_on_plateau",
              "Reduce on a plateau"
            ]
          ]
        },
        {
          "key": "warmup_steps",
          "label": "Warm-up steps",
          "type": "number",
          "default": 0,
          "help": "Gradually increase the learning rate during these initial updates.",
          "advanced": true,
          "min": 0
        },
        {
          "key": "per_device_eval_batch_size",
          "label": "Validation examples per GPU",
          "type": "number",
          "default": 1,
          "help": "Number of recordings evaluated together on each GPU.",
          "advanced": true,
          "min": 1
        },
        {
          "key": "periodic_validation_max_rows",
          "label": "Development sample limit",
          "type": "number",
          "default": 0,
          "help": "Zero uses the complete development set. A smaller sample saves time but gives a less stable quality estimate.",
          "advanced": true,
          "min": 0
        },
        {
          "key": "source_sampling_weights",
          "label": "Training source shares",
          "type": "source_weights",
          "default": {},
          "help": "Set one nonnegative weight per source. Weights are normalized by example. A zero weight excludes that source from training and keeps its development data."
        },
        {
          "key": "selection_subsets",
          "label": "Development scoring subsets",
          "type": "string_list",
          "default": [],
          "help": "Subset names separated by commas. Their mean word error rate selects the checkpoint. Leave empty to use the existing selection metric."
        },
        {
          "key": "feature_time_mask_probability",
          "label": "Time mask probability",
          "type": "number",
          "default": 0,
          "help": "Probability of masking an example during training. Zero disables masking. Evaluation and inference are unchanged.",
          "min": 0,
          "max": 1
        },
        {
          "key": "feature_time_mask_fraction",
          "label": "Maximum masked fraction",
          "type": "number",
          "default": 0.05,
          "help": "Maximum fraction of valid frames in each time mask.",
          "min": 0,
          "max": 0.25,
          "advanced": true
        },
        {
          "key": "feature_time_mask_count",
          "label": "Masks per example",
          "type": "number",
          "default": 2,
          "help": "Maximum number of time masks per selected example.",
          "min": 1,
          "max": 8,
          "advanced": true
        },
        {
          "key": "feature_time_mask_max_frames",
          "label": "Maximum frames per mask",
          "type": "number",
          "default": 8,
          "help": "Upper bound on each mask width in cached audio frames.",
          "min": 1,
          "max": 64,
          "advanced": true
        },
        {
          "key": "vocabulary_policy",
          "label": "Reader word dictionary",
          "type": "select",
          "default": "preserve",
          "options": [
            [
              "preserve",
              "Keep saved reader dictionary"
            ],
            [
              "extend",
              "Extend from prepared dataset"
            ]
          ],
          "help": "Extension keeps existing word IDs, vectors and trained weights. New word vectors use the base text encoder on CUDA. Use a dataset with an extended dictionary.",
          "when": {
            "method": [
              "ctc_head"
            ]
          },
          "advanced": true
        }
      ]
    },
    {
      "type": "evaluate",
      "version": 1,
      "label": "Evaluate model",
      "description": "Measure the selected speech package on a held-out dataset using CUDA.",
      "inputs": [
        {
          "key": "model",
          "type": "model",
          "required": true,
          "label": "Model to check",
          "description": "Measure the quality and performance of this model on the selected dataset split."
        },
        {
          "key": "dataset",
          "type": "dataset",
          "required": true,
          "label": "Prepared dataset",
          "description": "Select a checked dataset version. The action settings choose its training, development or test split."
        },
        {
          "key": "after",
          "type": "report",
          "required": false,
          "description": "Wait for this report or quality condition before starting. An unselected condition branch skips this action.",
          "label": "Start after"
        }
      ],
      "output": "report",
      "fields": [
        {
          "key": "node_name",
          "label": "Execution node",
          "type": "node",
          "default": "",
          "help": "The connected node that performs this action. Select a node with the required files and GPU memory."
        },
        {
          "key": "method",
          "label": "Evaluation method",
          "type": "select",
          "default": "ctc_evaluate",
          "help": "Speech evaluation measures word and character errors. Text evaluation measures held-out loss and perplexity. Both use CUDA.",
          "options": [
            [
              "ctc_evaluate",
              "Speech recognition"
            ],
            [
              "sft_evaluate",
              "Text model or LoRA"
            ]
          ]
        },
        {
          "key": "gpu_ids",
          "label": "GPUs",
          "type": "gpus",
          "default": [],
          "help": "Select explicit GPUs. Every selected GPU holds a model replica. Select devices with enough free memory; other devices stay outside this job."
        },
        {
          "key": "max_minutes",
          "label": "Time limit · minutes",
          "type": "number",
          "default": 60,
          "help": "Maximum wall time in minutes after compute starts. Work can finish earlier. Two GPUs for 60 minutes use 2 GPU-hours.",
          "min": 0.01,
          "max": 10080
        },
        {
          "key": "split",
          "label": "Evaluation split",
          "type": "split",
          "default": "test",
          "help": "Select a held-out split from the verified dataset version. Test splits measure final quality. Validation data selects checkpoints during training."
        }
      ]
    },
    {
      "type": "place_model",
      "version": 1,
      "label": "Move model to node",
      "description": "Transfer the verified model archive before device checks.",
      "inputs": [
        {
          "key": "model",
          "type": "model",
          "required": true,
          "label": "Stored model",
          "description": "Copy this verified storage package to the selected execution node before another action uses it."
        },
        {
          "key": "after",
          "type": "report",
          "required": false,
          "description": "Wait for this report or quality condition before starting. An unselected condition branch skips this action.",
          "label": "Start after"
        }
      ],
      "output": "model",
      "fields": [
        {
          "key": "node_name",
          "label": "Execution node",
          "type": "node",
          "default": "",
          "help": "The connected node that performs this action. Select a node with the required files and GPU memory."
        },
        {
          "key": "max_minutes",
          "label": "Time limit · minutes",
          "type": "number",
          "default": 60,
          "help": "Maximum wall time in minutes after compute starts. Work can finish earlier. Two GPUs for 60 minutes use 2 GPU-hours.",
          "min": 0.01,
          "max": 10080
        }
      ]
    },
    {
      "type": "device",
      "version": 1,
      "label": "Test on device",
      "description": "Measure the selected speech package on a held-out dataset using CUDA.",
      "inputs": [
        {
          "key": "model",
          "type": "model",
          "required": true,
          "label": "Model to check",
          "description": "Select the speech model for the device test."
        },
        {
          "key": "dataset",
          "type": "dataset",
          "required": true,
          "label": "Prepared dataset",
          "description": "Select a checked dataset version. The action settings choose its training, development or test split."
        },
        {
          "key": "after",
          "type": "report",
          "required": false,
          "description": "Wait for this report or quality condition before starting. An unselected condition branch skips this action.",
          "label": "Start after"
        }
      ],
      "output": "report",
      "fields": [
        {
          "key": "node_name",
          "label": "Execution node",
          "type": "node",
          "default": "",
          "help": "The connected node that performs this action. Select a node with the required files and GPU memory."
        },
        {
          "key": "method",
          "label": "Evaluation method",
          "type": "select",
          "default": "ctc_evaluate",
          "help": "Speech evaluation measures word and character errors. Text evaluation measures held-out loss and perplexity. Both use CUDA.",
          "options": [
            [
              "ctc_evaluate",
              "Speech recognition"
            ],
            [
              "sft_evaluate",
              "Text model or LoRA"
            ]
          ]
        },
        {
          "key": "gpu_ids",
          "label": "GPUs",
          "type": "gpus",
          "default": [],
          "help": "Select explicit GPUs. Every selected GPU holds a model replica. Select devices with enough free memory; other devices stay outside this job."
        },
        {
          "key": "max_minutes",
          "label": "Time limit · minutes",
          "type": "number",
          "default": 60,
          "help": "Maximum wall time in minutes after compute starts. Work can finish earlier. Two GPUs for 60 minutes use 2 GPU-hours.",
          "min": 0.01,
          "max": 10080
        },
        {
          "key": "split",
          "label": "Evaluation split",
          "type": "split",
          "default": "test",
          "help": "Select a held-out split from the verified dataset version. Test splits measure final quality. Validation data selects checkpoints during training."
        }
      ]
    },
    {
      "type": "model_report",
      "version": 1,
      "label": "Model report",
      "description": "Combine complete checks for one model. Show its package size, quantization, observed memory, speed and measurement hardware. This report does not grant model acceptance.",
      "inputs": [
        {
          "key": "model",
          "type": "model",
          "required": true,
          "label": "Selected model",
          "description": "Use the same selected model that the connected quality and performance checks measured."
        },
        {
          "key": "checks",
          "type": "report",
          "multiple": true,
          "required": true,
          "label": "Complete measurements",
          "description": "Connect quality and performance checks for these exact weights. Measurements from different devices remain separate."
        },
        {
          "key": "after",
          "type": "artifact",
          "required": false,
          "label": "After saving",
          "description": "Optionally wait until the model has been saved."
        }
      ],
      "output": "report",
      "fields": []
    },
    {
      "type": "compare",
      "version": 1,
      "label": "Compare results",
      "description": "Compare measurements from the same dataset version and split.",
      "inputs": [
        {
          "key": "candidate",
          "type": "report",
          "required": true,
          "label": "Candidate result",
          "description": "Compare this measured result with the reference using the selected metric."
        },
        {
          "key": "baseline",
          "type": "report",
          "required": true,
          "label": "Reference result",
          "description": "Use a measured result from the same dataset version and split as the candidate."
        }
      ],
      "output": "report",
      "fields": [
        {
          "key": "metric",
          "label": "Metric",
          "type": "string",
          "default": "evaluation.languages.en.wer",
          "help": "Metric path within the evaluation report. For English word error use evaluation.languages.en.wer. Smaller word error is better."
        }
      ]
    },
    {
      "type": "condition",
      "version": 1,
      "label": "Check quality goal",
      "description": "Check a declared target and control downstream work.",
      "inputs": [
        {
          "key": "report",
          "type": "report",
          "required": true,
          "accepts": [
            "report",
            "model"
          ],
          "label": "Measured result",
          "description": "Connect an evaluation report or a measured model. After model selection, use goal.actual to check the desired WER reduction."
        }
      ],
      "output": "report",
      "fields": [
        {
          "key": "metric",
          "label": "Metric",
          "type": "string",
          "default": "evaluation.languages.en.wer",
          "help": "Metric path to check in the input report."
        },
        {
          "key": "operator",
          "label": "Comparison",
          "type": "select",
          "default": "lte",
          "help": "Compare a numeric limit or check an explicit boolean result.",
          "options": [
            [
              "lte",
              "At most"
            ],
            [
              "gte",
              "At least"
            ],
            [
              "is_true",
              "True"
            ],
            [
              "is_false",
              "False"
            ]
          ]
        },
        {
          "key": "target",
          "label": "Target value",
          "type": "number",
          "default": 0.1,
          "help": "The quality target for this experiment. A word error rate of 0.1 means 10%.",
          "min": 0,
          "when": {
            "operator": [
              "lte",
              "gte"
            ]
          }
        },
        {
          "key": "continue_when",
          "label": "Continue when",
          "type": "select",
          "default": "passed",
          "help": "Choose which result permits downstream work. The other branch is skipped.",
          "options": [
            [
              "passed",
              "Goal met"
            ],
            [
              "failed",
              "Goal not met"
            ]
          ]
        },
        {
          "key": "purpose",
          "type": "select",
          "label": "Condition purpose",
          "default": "quality",
          "options": [
            [
              "quality",
              "Quality goal"
            ],
            [
              "branch",
              "Branch decision"
            ]
          ],
          "help": "A missed quality goal sends a warning. An unselected branch is a normal decision and does not send a goal failure warning."
        }
      ]
    },
    {
      "type": "publish",
      "version": 1,
      "label": "Save model",
      "description": "Verify publication and register the selected output in Model Library.",
      "inputs": [
        {
          "key": "model",
          "type": "model",
          "required": true,
          "label": "Selected model",
          "description": "Save this selected model after its complete final checks."
        },
        {
          "key": "check",
          "type": "report",
          "required": false,
          "label": "Final check",
          "description": "Connect a complete check of the selected model before saving its version."
        },
        {
          "key": "additional_check",
          "type": "report",
          "required": false,
          "label": "Additional complete check",
          "description": "A second full check for the exact selected model, such as an accented speech test."
        }
      ],
      "output": "artifact",
      "fields": [
        {
          "key": "storage_node",
          "label": "Result storage",
          "type": "node",
          "default": "",
          "help": "Storage node for the final verified archive. Select the same node used by the upstream publication."
        },
        {
          "key": "max_test_wer",
          "label": "Maximum test WER",
          "type": "number",
          "min": 0,
          "default": 0.25,
          "help": "Both ordinary and accented test WER must meet this limit. Use a fraction."
        },
        {
          "key": "name",
          "label": "Model name",
          "type": "string",
          "default": "Trained model",
          "help": "Name shown in Model Library. Production planes are changed only by a separate deployment action."
        }
      ]
    },
    {
      "type": "calibrate",
      "version": 1,
      "label": "Calibrate speech reader",
      "description": "Compare blank decisions on development audio with one acoustic pass.",
      "inputs": [
        {
          "key": "model",
          "type": "model",
          "required": true,
          "label": "Reader to calibrate",
          "description": "Use this reader's weights and vocabulary for decoder calibration."
        },
        {
          "key": "dataset",
          "type": "dataset",
          "required": true,
          "label": "Development dataset",
          "description": "Compare decoder settings on the development split. Held-out test rows do not select a setting."
        },
        {
          "key": "after",
          "type": "report",
          "required": false,
          "label": "Start after",
          "description": "Wait until this result is complete. A quality condition can skip this action when it selects another branch."
        },
        {
          "key": "baseline",
          "type": "model",
          "required": false,
          "label": "Quality reference",
          "description": "Use this reference model's development scores to limit quality loss on protected subsets."
        }
      ],
      "output": "model",
      "fields": [
        {
          "key": "node_name",
          "label": "Execution node",
          "type": "node",
          "default": "",
          "help": "The connected node that performs this action. Select a node with the required files and GPU memory."
        },
        {
          "key": "gpu_ids",
          "label": "GPUs",
          "type": "gpus",
          "default": [],
          "help": "Select explicit GPUs. Every selected GPU holds a model replica. Select devices with enough free memory; other devices stay outside this job."
        },
        {
          "key": "max_minutes",
          "label": "Time limit · minutes",
          "type": "number",
          "default": 60,
          "help": "Maximum wall time in minutes after compute starts. Work can finish earlier. Two GPUs for 60 minutes use 2 GPU-hours.",
          "min": 0.01,
          "max": 10080
        },
        {
          "key": "split",
          "label": "Calibration split",
          "type": "select",
          "default": "validation",
          "help": "Calibration uses development audio only.",
          "options": [
            [
              "validation",
              "Development"
            ]
          ]
        },
        {
          "key": "selection_subsets",
          "label": "Development scoring subsets",
          "type": "string_list",
          "default": [],
          "help": "Subset names used for mean word error rate. All named subsets must be present."
        },
        {
          "key": "blank_bias_candidates",
          "label": "Blank bias candidates",
          "type": "number_list",
          "default": [
            -2,
            -1,
            -0.5,
            0,
            0.5,
            1
          ],
          "help": "Offsets adjust how often the decoder emits no text. Negative values can reduce missing words. Include 0 to check the decoder without an offset. Use 1 to 21 distinct numbers from -10 to 10."
        },
        {
          "key": "calibrate_by_language",
          "label": "Calibrate each language",
          "type": "boolean",
          "default": true,
          "help": "Compare language-specific blank offsets on development data. Explicit language hints use the selected offset; automatic and mixed language requests use the joint offset."
        },
        {
          "key": "retention_subsets",
          "label": "Subsets with no regression",
          "type": "string_list",
          "default": [],
          "help": "Subset names that must not exceed the connected baseline word error rate."
        },
        {
          "key": "retention_limits",
          "label": "Maximum WER by subset",
          "type": "named_limits",
          "default": {},
          "help": "Comma-separated subset=limit pairs, for example dev-clean=0.05, dev-other=0.121. Every named subset must be present and meet its limit."
        },
        {
          "key": "checkpoint_mode",
          "type": "select",
          "label": "Checkpoint selection",
          "default": "exported",
          "options": [
            [
              "exported",
              "Exported reader"
            ],
            [
              "all_saved",
              "All saved reader checkpoints"
            ]
          ],
          "help": "Calibrate the exported reader, or compare it with every saved checkpoint before choosing. Only development data controls this choice."
        },
        {
          "key": "max_checkpoint_candidates",
          "type": "number",
          "label": "Maximum checkpoint candidates",
          "default": 32,
          "min": 1,
          "max": 128,
          "help": "A hard limit for this comparison. NAIM stops with an error if more checkpoints exist. It never drops candidates without notice."
        }
      ]
    },
    {
      "type": "audit",
      "version": 1,
      "label": "Audit speech labels",
      "description": "Compare a fixed training sample with a CUDA teacher. Source labels are kept.",
      "inputs": [
        {
          "key": "model",
          "type": "model",
          "required": true,
          "label": "Reader to inspect",
          "description": "Select the speech reader for the diagnostic checks."
        },
        {
          "key": "dataset",
          "type": "dataset",
          "required": true,
          "label": "Prepared dataset",
          "description": "Use this checked speech dataset for the selected reader diagnostics."
        },
        {
          "key": "after",
          "type": "report",
          "required": false,
          "label": "Start after",
          "description": "Wait until this result is complete. A quality condition can skip this action when it selects another branch."
        }
      ],
      "output": "report",
      "fields": [
        {
          "key": "node_name",
          "label": "Execution node",
          "type": "node",
          "default": "",
          "help": "The connected node that performs this action. Select a node with the required files and GPU memory."
        },
        {
          "key": "gpu_ids",
          "label": "GPUs",
          "type": "gpus",
          "default": [],
          "help": "Select explicit GPUs. Every selected GPU holds a model replica. Select devices with enough free memory; other devices stay outside this job."
        },
        {
          "key": "max_minutes",
          "label": "Time limit · minutes",
          "type": "number",
          "default": 60,
          "help": "Maximum wall time in minutes after compute starts. Work can finish earlier. Two GPUs for 60 minutes use 2 GPU-hours.",
          "min": 0.01,
          "max": 10080
        },
        {
          "key": "audit_sources",
          "label": "Audit sources",
          "type": "string_list",
          "default": [],
          "help": "Source names. Each source contributes equal short and long samples."
        },
        {
          "key": "audit_per_length",
          "label": "Clips per length group",
          "type": "number",
          "default": 50,
          "help": "Clips per source with duration below eight seconds, and the same number with longer duration.",
          "min": 1,
          "max": 1000
        },
        {
          "key": "seed",
          "label": "Sample seed",
          "type": "number",
          "default": 42,
          "help": "A stable seed for audit sampling.",
          "min": 0,
          "max": 2147483647
        }
      ]
    },
    {
      "type": "select_model",
      "version": 1,
      "label": "Keep better speech reader",
      "description": "Keep the eligible model with lower development word error rate. Ties retain the baseline.",
      "inputs": [
        {
          "key": "candidate",
          "type": "model",
          "required": true,
          "label": "Candidate model",
          "description": "Consider this calibrated reader if it passes the quality limits and improves development WER."
        },
        {
          "key": "baseline",
          "type": "model",
          "required": true,
          "label": "Reference model",
          "description": "Compare against this reader on the same development data. Keep it when the candidate does not pass the quality limits or improve WER."
        }
      ],
      "output": "model",
      "fields": [
        {
          "key": "desired_wer_reduction_percent",
          "label": "Desired WER reduction (%)",
          "type": "number",
          "default": 0,
          "min": 0,
          "max": 100,
          "help": "Desired relative reduction in mean development WER from the original reference. Zero disables this target. A missed target is reported and final testing still runs. Quality limits still control model selection."
        }
      ]
    }
  ]
})CATALOG"
