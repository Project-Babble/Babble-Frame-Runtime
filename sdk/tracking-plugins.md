# Tracking plugins

A shared library can add a camera or a tracking model to the runtime, with no change to the runtime itself:

| Plugin kind | What it does | Header | Config |
|-------------|--------------|--------|--------|
| Source      | Reads a camera or tracker and gives its frames to the runtime. | [`source_plugin.h`](include/babble/source_plugin.h) | `sources.<name>`, `"type": "plugin"` |
| Model       | Turns frames into tracked values. | [`model_plugin.h`](include/babble/model_plugin.h) | `pipelines.<name>`, `"type": "plugin"` |
| Output      | Sends the tracked values somewhere. | [`output_plugin.h`](include/babble/output_plugin.h) | `sinks.<name>`, `"type": "plugin"` |

The two tracking kinds work separately. A source plugin can feed a built-in model, and a model plugin can read a
built-in camera. The source and model interfaces are new and can still change; each has its own ABI number, and the
runtime refuses a plugin with another number.

The tests have a small plugin of each kind: [`test_source.cpp`](../runtime/tests/plugins/test_source.cpp) and
[`test_model.cpp`](../runtime/tests/plugins/test_model.cpp).

The easy way to install a plugin is a folder with a `plugin.json` file, which the user turns on in the Babble tab: see
[plugin-packages.md](plugin-packages.md).

## Config

Without a `plugin.json`, a plugin needs entries in `config.json`. This replaces the USB face tracker and its model with two plugins:

```json
{
  "mouth_source": "usb",
  "sources": {
    "face": { "type": "plugin", "library": "my_tracker", "process_fps": 60 }
  },
  "pipelines": {
    "face": { "type": "plugin", "library": "my_model", "config": { "some_key": 1 } }
  }
}
```

`mouth_source` is only for dev builds, where it selects the `face` source and not the mouth cameras of the headset.
The app's mouth switch controls the source with the name `face`, so use that name for a mouth tracker.

| Key       | Meaning                                                                                       |
|-----------|-----------------------------------------------------------------------------------------------|
| `library` | A bare name is `lib<name>.so` in `~/.local/share/babble-frame-runtime/plugins/`, or else in the `plugins` folder next to `babble-runtime`. A value with a `/` or with `.so` at the end is a path. |
| `config`  | An object that the plugin gets as JSON text. Its keys are the plugin's own.                    |

The other common keys of sources and pipelines work as for the built-in types. The default `face` source passes on
only 30 frames per second, so set `process_fps` to the rate of your camera. A source plugin also has `no_frames_timeout_ms` (default 2000): the device is closed and opened
again after this time without a frame. 0 turns this off.

A plugin that cannot load is written to the log and left out. The changes apply when the runtime restarts.

## Writing a source plugin

The library exports `const babble_source_v1 *babble_source_plugin_v1(void)`. The runtime owns the thread and calls:

1. `open()` when tracking is on and the headset is worn. Return 0 while the device is not plugged in. The runtime asks
   again each second.
2. `read()` in a loop. Wait for data and give each frame to `host->submit()`, which copies it.
3. `close()` when the user turns tracking off, takes the headset off, or the runtime stops, and also after `read()`
   returned -1.

Do not start threads or write retry code: after an error, log the cause and return -1. The runtime shows the cause and
tries again with a growing delay (`reopen_backoff_ms`).

The runtime has about 2 seconds to stop, so `open()`, `read()` and `close()` must be quick. If `open()` has many
steps, check `host->stopping()` between them.

Frames are 8-bit gray. A camera with two views gives both in one `submit()`.

### A list of devices

If the user must pick a device, such as one of the cameras in the network, the library can also export
`const babble_devices_v1 *babble_devices_plugin_v1(void)` from [`device_plugin.h`](include/babble/device_plugin.h). It
has one function, `find()`:

1. Look for devices for `timeout_ms` at most, and check `host->stopping()` often.
2. Give each device to `host->found()` as soon as you know it. The user sees it at once.
3. Return 0, or log the cause and return -1.

The runtime calls `find()` on its own thread when the user opens the list or presses **Scan**, also while the source
streams or before the restart that starts the plugin. It never calls it while the plugin is off.

The `id` of a device is saved as the choice of the user, so it must stay the same. An IP address can change, so use a
serial number, a MAC address or an mDNS name. Put the address in `detail`.

The plugin needs a `plugin.json` with an [option of the kind `"device"`](plugin-packages.md#a-list-of-devices).

## Writing a model plugin

The library exports `const babble_model_api_v1 *babble_model_plugin_v1(void)`.

1. In `create()`, load the models with `host->model_load()` and register the values with `host->add_signal()`.
2. In `process()`, prepare the image, call `host->model_run()`, and give the values to `host->publish()`.
3. In `reset()`, forget filters and calibration. The next frame can be from another person.

The runtime runs the `.pte` models itself, so a plugin does not contain ExecuTorch. The model can use only the
operators of the XNNPACK backend and the ones that [`build_executorch.sh`](../tools/build_executorch.sh) adds. Values are always `float`, also for
a half-precision model.

Use the signal names of the built-in models (`kShapes` in
[`babble_mono_face.h`](../runtime/src/model/babble_mono_face.h)), because the outputs know what they mean.
The runtime publishes the neutral values when tracking stops.

## Building and installing

Build a plugin on the headset or with an aarch64 cross compiler. The
[`CMakeLists.txt`](templates/output_plugin/CMakeLists.txt) of the output plugin template shows the needed compiler
options. Then put the `.so`, its model files and a
[`plugin.json`](plugin-packages.md) in one folder, and copy it to `~/.local/share/babble-frame-runtime/plugins/`. Updates
of the runtime do not touch this folder.

A plugin runs inside the runtime with all its rights, so install only plugins that you trust.
