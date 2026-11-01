"""Select upper audio layers without changing the remaining encoder."""
import math


def enable_upper_layers(encoder, config):
    count = config.get("trainable_encoder_layers", 2)
    layers = getattr(encoder, "layers", None)
    if isinstance(count, bool) or not isinstance(count, int) or not layers or not 1 <= count <= len(layers):
        raise ValueError("select a positive number of existing upper audio layers")
    rate = config.get("encoder_learning_rate", 1e-7)
    if isinstance(rate, bool) or not isinstance(rate, (int, float)) or not math.isfinite(rate) or rate <= 0:
        raise ValueError("encoder learning rate must be finite and positive")
    for layer in layers[-count:]:
        # Keep small optimizer updates in float32; autocast still handles compute.
        layer.float().requires_grad_(True)


def optimizer_groups(model, decay_names, reader_rate, encoder_rate, decay):
    groups = []
    for encoder in [False, True]:
        for use_decay in [False, True]:
            parameters = [parameter for name, parameter in model.named_parameters()
                if parameter.requires_grad and name.startswith("encoder.") == encoder and (name in decay_names) == use_decay]
            if parameters:
                groups.append({"params": parameters, "lr": encoder_rate if encoder else reader_rate,
                               "weight_decay": decay if use_decay else 0})
    return groups
