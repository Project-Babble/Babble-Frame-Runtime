# Plugin folders and the Plugins page

A plugin that is a folder with a `plugin.json` file shows on the **Plugins** page of the Babble tab, under Settings.
The user can turn it on and off there, change its settings and remove it, with no config file to edit.

## Install a plugin

1. Copy the folder of the plugin to `~/.local/share/babble-frame-runtime/plugins/` on the headset.
2. Open Settings > Plugins. The page looks for new plugins when it opens. **Rescan** looks again.
3. Turn the plugin on. A mouth plugin is also a choice of Mouth Tracking > Mouth Tracking Source.

An output plugin starts and stops at once. A mouth plugin starts after a restart of the runtime: press
**Restart to Apply**. SteamVR stays open.

A plugin can have one of these problems, and its row then shows the cause:

- Its folder is not complete, or its `plugin.json` has an error. The plugin then has no switch.
- It was made for another version of Babble, or it did not start.

A plugin runs inside the runtime with all its rights, so install only plugins that you trust. The runtime does not load
the code of a plugin that is off.

**Remove** is on the page of a plugin that is off. It deletes the folder of the plugin.

## plugin.json

```json
{
  "manifest": 1,
  "name": "My Tracker",
  "short_name": "Mine",
  "version": "1.0",
  "description": "Tracks the mouth with my camera.",
  "provides": "mouth",
  "source": "my_tracker",
  "model": "my_model",
  "fps": 60,
  "files": ["my_model.pte"],
  "options": [
    { "id": "gain", "label": "Gain", "values": [1, 2], "labels": ["Low", "High"] }
  ]
}
```

| Key           | Meaning                                                                                      |
|---------------|----------------------------------------------------------------------------------------------|
| `manifest`    | The version of this format. It is 1.                                                         |
| `name`        | The name on the page. The default is the name of the folder.                                 |
| `short_name`  | A name for the small button on the Mouth Tracking page. The default is `name`.               |
| `version`, `description` | Text for the page.                                                                |
| `provides`    | `"mouth"` for a camera or a model of the mouth, or `"output"`.                               |
| `source`, `model` | The libraries of a mouth plugin, a [source plugin and a model plugin](tracking-plugins.md). One is enough: the built-in USB camera or mouth model then does the other part. |
| `fps`         | The frame rate of the camera of a mouth plugin. In a dev build, the Mouth Tracking Rate setting can lower it. |
| `library`     | The library of an output plugin.                                                             |
| `files`       | More files that the plugin needs. The page tells the user if one is missing.                 |
| `options`     | The settings of the plugin.                                                                  |

All files are in the folder of the plugin. `"my_tracker"` is the file `libmy_tracker.so`, and a name with `.so` at the
end is used as it is. A text can have 200 characters at most. The name of the folder is the id of the plugin: use only letters,
digits, `-` and `_`, and start with a letter. The same is true for the `id` of an option.

Each option has these keys:

| Key        | Meaning                                                                                         |
|------------|-------------------------------------------------------------------------------------------------|
| `id`       | The key in the `config` object that `create()` gets.                                            |
| `label`    | The text on the page.                                                                           |
| `kind`     | `"choice"` (the default) shows buttons. `"text"` opens the keyboard. `"device"` opens a list of the [devices that the plugin finds](#a-list-of-devices). |
| `values`, `labels` | The values of a choice, and their texts.                                                |
| `default`  | The value until the user changes it. A choice uses its first value if this is not there.        |
| `numeric`  | true if a text option is a whole number.                                                        |
| `validate` | `"port"` or `"ipv4"` checks the text.                                                           |

### A list of devices

A plugin for a wireless camera can let the user pick the camera from a list:

```json
"options": [{ "id": "camera", "label": "Wireless Camera", "kind": "device" }]
```

The row opens a page with the devices that the plugin finds, a **Scan** button, and a row to type an address. The
library in `source` finds the devices: see [tracking-plugins.md](tracking-plugins.md#a-list-of-devices). A plugin can
have one such option, and it must have a `source`.

The plugin gets the choice in its `config` object as text, which is one of these:

- `""`: the user picked **Automatic**. Use the first device that you find.
- The `id` of a device. Look up its current address when you open it.
- The text that the user typed, such as `192.168.1.50` or `http://192.168.1.50:81/stream`.

A new choice takes effect at once: the runtime closes the camera, makes the source plugin again with the new `config`
and opens it. The model plugin keeps the config that it got at start. The other settings of a mouth plugin need a
restart of the runtime.

## Settings

The app saves the choices in `settings.json`, and `config.json` can have the same keys:

- `mouth_plugin`: the id of the mouth plugin, or `""` for the built-in USB camera. In a dev build, `mouth_source` must
  also be `"usb"`.
- `plugins.<id>.<option>`: the settings of a mouth plugin.
- `outputs.<id>`: turns an output plugin on. Its settings are in `sinks.<id>.config`.

A library without a folder and a `plugin.json` still works with entries in `config.json`, but the Plugins page does not
show it. See [tracking-plugins.md](tracking-plugins.md).
