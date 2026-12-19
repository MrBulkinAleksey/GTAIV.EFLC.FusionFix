"""Browse local RenderScene recordings on Windows or Linux with Wine and DXR."""
import argparse
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

MODES = ("21 Hybrid", "22 Path tracing", "15 Static", "17 Albedo",
         "18 Normals", "19 Surface", "20 Motion")


# Label, minimum, maximum, increment, recorded-state default.
CONTROLS = {
    "camera": (("Right m", -100, 100, .25, 0), ("Forward m", -100, 100, .25, 0),
               ("Up m", -100, 100, .25, 0), ("Yaw °", -180, 180, 5, 0), ("Pitch °", -90, 90, 5, 0)),
    "lighting": (("Sun ×", 0, 16, .25, 1), ("Azimuth °", -180, 180, 15, 0),
                 ("Ambient ×", 0, 16, .25, 1), ("Local ×", 0, 16, .25, 1), ("Fog ×", 0, 16, .25, 1)),
    "exposure": (("EV", -8, 8, .25, 0),),
}


def helper_path(path):
    if os.name == "nt":
        return str(path)
    # Wine prefixes normally expose the host filesystem through Z:.
    return "Z:" + str(path.resolve()).replace("/", chr(92))


def preview(path, box, focus):
    # The helper writes 32-bit top-down BI_RGB. Build a scaled PPM for Tk
    # without a separate image library or decoding a full-size Tk image.
    with path.open("rb") as stream:
        header = stream.read(54)
        offset, _, width, height, planes, bits, compression = struct.unpack_from("<IIiiHHI", header, 10)
        height = -height
        if (header[:2] != b"BM" or (planes, bits, compression) != (1, 32, 0)
                or not (0 < width <= 8192 and 0 < height <= 8192)):
            raise ValueError("Unexpected replay output format")
        step = max(1, (width + box[0] - 1) // box[0], (height + box[1] - 1) // box[1])
        w, h = (width + step - 1) // step, (height + step - 1) // step
        x0 = y0 = 0
        if focus is not None:
            step = 1
            w, h = min(width, box[0]), min(height, box[1])
            x0 = max(0, min(width - w, round(width * focus[0]) - w // 2))
            y0 = max(0, min(height - h, round(height * focus[1]) - h // 2))
        data = bytearray(w * h * 3)
        for out_y in range(h):
            stream.seek(offset + ((y0 + out_y * step) * width + x0) * 4)
            row = stream.read((width if step > 1 else w) * 4)
            start = out_y * w * 3
            end = start + w * 3
            for channel in range(3):
                data[start + channel:end:3] = row[2 - channel::4 * step]
    return tk.PhotoImage(data=f"P6\n{w} {h}\n255\n".encode() + data, format="PPM"), (width, height)


class Viewer:
    def __init__(self, root, helper, folder, wine):
        self.launcher = [] if os.name == "nt" else [wine]
        self.root, self.helper, self.folder = root, helper, folder
        self.job = self.scene = self.image = self.report = self.overrides = None
        self.sequence = 0
        self.staged = self.generated = None
        self.session = self.session_frame = None
        self.focus = self.pinned = self.resize_job = None
        self.split = .5
        self.fields = {}
        self.current_label = self.pin_label = ""
        root.title("RenderScene · DX12")
        root.geometry("1200x840")
        root.minsize(1020, 560)
        root.protocol("WM_DELETE_WINDOW", self.close)
        bar = ttk.Frame(root, padding=8)
        bar.pack(fill="x")
        ttk.Button(bar, text="Open scene", command=self.open).pack(side="left")
        self.mode = ttk.Combobox(bar, values=MODES, state="readonly", width=16)
        self.mode.current(0)
        self.mode.pack(side="left", padx=8)
        ttk.Label(bar, text="History").pack(side="left")
        self.history = ttk.Spinbox(bar, from_=0, to=600, width=5)
        self.history.set(0)
        self.history.pack(side="left", padx=6)
        for title, action in [("Materials", self.materials), ("Reset", self.reset),
                              ("Render", self.render), ("Save BMP", self.save),
                              ("Report", self.save_report)]:
            ttk.Button(bar, text=title, command=action).pack(side="left", padx=2)
        controls = ttk.Frame(root, padding=(8, 0))
        controls.pack(fill="x")
        for group, specs in CONTROLS.items():
            line = ttk.Frame(controls)
            line.pack(side="top", fill="x", pady=2)
            for label, low, high, step, default in specs:
                ttk.Label(line, text=label, width=11).pack(side="left")
                field = ttk.Spinbox(line, from_=low, to=high, increment=step, width=7)
                field.set(default)
                field.pack(side="left", padx=(0, 12))
                self.fields[label] = field
            if group == "exposure":
                ttk.Label(line, text="Upscale", width=8).pack(side="left")
                self.upscale_backend = ttk.Combobox(line, values=("off", "auto", "fsr", "dlss"), width=6, state="readonly")
                self.upscale_backend.set("off")
                self.upscale_backend.pack(side="left", padx=(0, 6))
                self.upscale_quality = ttk.Combobox(line, values=("native", "quality", "balanced", "performance", "ultra"), width=11, state="readonly")
                self.upscale_quality.set("quality")
                self.upscale_quality.pack(side="left", padx=(0, 10))
                for name, action in [("Save view", self.save_view), ("Load view", self.load_view),
                                     ("Pin A", self.pin), ("Clear A", self.unpin)]:
                    ttk.Button(line, text=name, command=action).pack(side="left", padx=2)
                demo = ttk.Menubutton(line, text="Demo")
                choices = tk.Menu(demo, tearoff=False)
                for name in ("materials", "effects", "lighting", "transmission"):
                    choices.add_command(label=name.title(), command=lambda key=name: self.demo(key))
                demo.configure(menu=choices)
                demo.pack(side="left", padx=2)
                ttk.Label(line, text="Drag to compare. Right-click for 1:1 / fit.").pack(side="left", padx=10)
        self.frame = tk.Scale(root, from_=1, to=1, orient="horizontal", label="Frame", resolution=1)
        self.frame.pack(fill="x", padx=8)
        self.status = tk.StringVar(value="Open a trusted local .ffscene recording.")
        ttk.Label(root, textvariable=self.status, padding=8).pack(side="bottom", fill="x")
        self.display = tk.Canvas(root, bg="#171b21", highlightthickness=0)
        self.display.pack(expand=True, fill="both")
        self.display.bind("<Button-3>", self.zoom)
        self.display.bind("<Button-1>", self.drag)
        self.display.bind("<B1-Motion>", self.drag)
        self.display.bind("<Configure>", self.resize)
        root.bind("<Return>", lambda event: self.render())

    def defaults(self):
        for specs in CONTROLS.values():
            for label, _, _, _, default in specs:
                self.fields[label].set(default)
        self.upscale_backend.set("off")
        self.upscale_quality.set("quality")

    def settings(self):
        lines = []
        for group, specs in CONTROLS.items():
            values = []
            for label, low, high, _, _ in specs:
                value = float(self.fields[label].get())
                if not math.isfinite(value) or not low <= value <= high:
                    raise ValueError(f"{label} must be between {low} and {high}")
                values.append(f"{value:.8g}")
            lines.append(" ".join([group, *values]))
        backend = self.upscale_backend.get()
        if backend and backend != "off":
            lines.append(f"upscale {backend} {self.upscale_quality.get()}")
        return "\n".join(lines) + "\n"

    def save_view(self):
        path = filedialog.asksaveasfilename(defaultextension=".txt", initialfile="view.txt")
        if path:
            try:
                Path(path).write_text(self.settings(), encoding="ascii")
            except (OSError, ValueError) as error:
                messagebox.showerror("View settings", str(error))

    def load_view(self):
        if self.job:
            return
        path = filedialog.askopenfilename(filetypes=[("View settings", "*.txt")])
        if not path:
            return
        try:
            values = {}
            upscale = None
            for line in Path(path).read_text(encoding="utf-8-sig").splitlines():
                words = line.partition("#")[0].split()
                if not words:
                    continue
                if words[0] == "upscale":
                    if len(words) not in (3, 4) or words[1] not in ("off", "none", "auto", "fsr", "dlss") or \
                       words[2] not in ("native", "quality", "balanced", "performance", "ultra"):
                        raise ValueError(f"Invalid upscale line: {line}")
                    upscale = ("off" if words[1] == "none" else words[1], words[2])
                    continue
                specs = CONTROLS.get(words[0])
                if not specs or len(words) != len(specs) + 1:
                    raise ValueError(f"Unknown settings line: {line}")
                for (label, low, high, _, _), raw in zip(specs, words[1:]):
                    value = float(raw)
                    if not low <= value <= high:
                        raise ValueError(f"Out of range: {label}")
                    values[label] = value
        except (OSError, ValueError) as error:
            messagebox.showerror("View settings", str(error))
            return
        self.defaults()
        for label, value in values.items():
            self.fields[label].set(value)
        if upscale:
            self.upscale_backend.set(upscale[0])
            self.upscale_quality.set(upscale[1])
        self.render()

    def pin(self):
        if self.job or not self.image:
            return
        if self.pinned and self.pinned != self.image:
            self.pinned.unlink(missing_ok=True)
        self.pinned = self.image
        self.pin_label = self.current_label
        self.refresh()

    def unpin(self):
        if self.pinned and self.pinned != self.image:
            self.pinned.unlink(missing_ok=True)
        self.pinned = None
        self.refresh()

    def resize(self, _event):
        if self.resize_job:
            self.root.after_cancel(self.resize_job)
        self.resize_job = self.root.after(200, self.refresh)

    def refresh(self):
        self.resize_job = None
        self.display.delete("all")
        self.reference = self.overlay = None
        if not self.image:
            return
        w, h = self.display.winfo_width(), self.display.winfo_height()
        box = (max(1, w), max(1, h))
        self.photo, resolution = preview(self.image, box, self.focus)
        self.origin = ((w-self.photo.width())//2, (h-self.photo.height())//2)
        self.display.create_image(*self.origin, anchor="nw", image=self.photo)
        if self.pinned:
            self.reference, reference_size = preview(self.pinned, box, self.focus)
            if resolution != reference_size:
                self.status.set("Preview sizes differ. Clear A or choose the same resolution.")
                return
            self.overlay = tk.PhotoImage(width=self.photo.width(), height=self.photo.height())
            self.display.create_image(*self.origin, anchor="nw", image=self.overlay)
            self.wipe()
            if not self.job:
                self.status.set(f"A  {self.pin_label}   |   B  {self.current_label}")
        elif not self.job:
            self.status.set(self.current_label)

    def zoom(self, event):
        if not self.image:
            return
        if self.focus is None:
            x, y = event.x - self.origin[0], event.y - self.origin[1]
            if not (0 <= x < self.photo.width() and 0 <= y < self.photo.height()):
                return
            self.focus = (x / self.photo.width(), y / self.photo.height())
        else:
            self.focus = None
        self.refresh()

    def drag(self, event):
        if self.pinned and self.overlay:
            self.split = min(1.0, max(0.0, (event.x-self.origin[0])/self.photo.width()))
            self.wipe()

    def wipe(self):
        x = round(self.photo.width()*self.split)
        h = self.photo.height()
        self.overlay.blank()
        if x:
            self.root.tk.call(str(self.overlay), "copy", str(self.reference), "-from", 0, 0, x, h, "-to", 0, 0)
        self.display.delete("divider")
        left, top = self.origin
        if 0 < x < self.photo.width():
            self.display.create_line(left+x, top, left+x, top+h, fill="white", tags="divider")

    def demo(self, name):
        if not self.job:
            self.stop_session()
            self.launch("--scene-demo", ".ffscene", demo=name)

    def open(self, path=None):
        if self.job:
            return
        path = path or filedialog.askopenfilename(filetypes=[
            ("Scenes and models", "*.ffscene *.gltf *.glb"), ("Scene archive", "*.ffscene"),
            ("glTF model", "*.gltf *.glb")])
        if not path:
            return
        self.stop_session()
        path = Path(path).resolve()
        if path.suffix.lower() in (".gltf", ".glb"):
            self.sequence += 1
            self.output = self.folder / f"{self.sequence}.bin"
            self.status.set(f"Importing {path.name}…")
            script = Path(__file__).with_name("import_gltf.py")
            try:
                with self.output.with_suffix(".err").open("wb") as errors:
                    self.job = subprocess.Popen([sys.executable, "-X", "utf8", str(script),
                                                 str(path), str(self.output), "--stage"], stderr=errors)
            except OSError as error:
                messagebox.showerror("glTF", str(error))
                return
            self.root.after(100, self.poll)
            return
        for old in (self.image, self.pinned, self.report):
            if old:
                old.unlink(missing_ok=True)
        if self.generated and self.generated != path:
            self.generated.unlink(missing_ok=True)
            self.generated = None
        self.scene = path
        self.focus = self.image = self.report = self.overrides = self.pinned = None
        self.defaults()
        self.refresh()
        self.launch("--scene-info", ".txt")

    def materials(self):
        if self.job or not self.scene:
            return
        path = filedialog.askopenfilename(filetypes=[("Material overrides", "*.txt")])
        if path:
            self.overrides = Path(path).resolve()
            self.render()

    def reset(self):
        if self.job:
            return
        self.overrides = None
        self.defaults()
        self.render()

    def render(self):
        if self.job or not self.report:
            return
        history = self.history.get()
        if not history.isascii() or not history.isdigit() or not 0 <= int(history) <= 600:
            messagebox.showerror("History", "Use a value between 0 and 600.")
            return
        args = [self.mode.get().split()[0], str(self.frame.get()), history]
        try:
            settings = self.settings()
            config = self.folder / "view.txt"
            config.write_text(settings, encoding="ascii")
        except (ValueError, OSError) as error:
            messagebox.showerror("View settings", str(error))
            return
        args.extend([helper_path(self.overrides) if self.overrides else "-", helper_path(config)])
        self.pending_label = f"{self.mode.get()} · frame {args[1]} · history {history} · render {self.sequence+1}"
        # A material list may reference edited files, so only retain a GPU
        # scene when there are no external overrides and no temporal warm-up.
        retain = not self.overrides and not int(history)
        if retain and self.session_frame == args[1] and self.session.poll() is None:
            try:
                self.session.stdin.write(bytes([int(args[0])]))
                self.session.stdin.flush()
            except OSError:
                self.stop_session()
            else:
                self.sequence += 1
                self.session_index += 1
                self.job = self.session
                self.output = Path(f"{self.session_base}.{self.session_index}.bmp")
                self.status.set(f"Using resident scene · {self.pending_label}")
                self.root.after(50, self.poll)
                return
        self.stop_session()
        self.launch("--scene-preview" if retain else "--scene-replay", ".bmp", *args)

    def stop_session(self):
        session = self.session
        self.session = self.session_frame = None
        if session is None:
            return
        try:
            session.stdin.close()
        except OSError:
            pass
        try:
            session.wait(timeout=2)
        except subprocess.TimeoutExpired:
            session.terminate()
            session.wait()

    def launch(self, command, suffix, *args, demo=None):
        self.sequence += 1
        self.output = self.folder / f"{self.sequence}{suffix}"
        if command == "--scene-import":
            source = helper_path(self.staged)
            self.status.set("Writing scene archive…")
        elif command == "--scene-demo":
            source = demo
            self.status.set(f"Generating {source} study…")
        else:
            source = helper_path(self.scene)
            self.status.set(f"{self.scene.name} · " + (self.pending_label if args else "Reading archive…"))
        try:
            cmd = [*self.launcher, str(self.helper), command, source, helper_path(self.output), *args]
            retain = command == "--scene-preview"
            self.job = subprocess.Popen(cmd, cwd=self.helper.parent, stdin=subprocess.PIPE if retain else None)
            if retain:
                self.session, self.session_frame = self.job, args[1]
                self.session_base, self.session_index = self.output, 0
        except OSError as error:
            messagebox.showerror("Helper", str(error))
            return
        self.root.after(150, self.poll)

    def poll(self):
        retained = self.job is self.session
        result = self.job.poll()
        if result is None and not (retained and self.output.exists()):
            self.root.after(100, self.poll)
            return
        self.job = None
        try:
            if self.output.suffix == ".bin":
                detail = self.output.with_suffix(".err").read_text(encoding="utf-8", errors="replace").strip()
                if result or not self.output.exists():
                    self.output.unlink(missing_ok=True)
                    raise ValueError(detail[-1400:] or "glTF conversion failed")
                if detail:
                    messagebox.showwarning("glTF", detail[-1400:])
                self.history.set(0)
                self.staged = self.output
                self.launch("--scene-import", ".ffscene")
                return
            if self.staged:
                self.staged.unlink(missing_ok=True)
                self.staged = None
            if result or not self.output.exists():
                log = Path(str(self.session_base if retained else self.output) + ".log")
                detail = log.read_text(errors="replace")[-1400:] if log.exists() else ""
                raise ValueError(f"Helper exit code {result}\n{detail}")
            if self.output.suffix == ".ffscene":
                self.open(self.output)
                self.generated = self.scene
                return
            if self.output.suffix == ".txt":
                with self.output.open(encoding="ascii") as report:
                    count = int(report.readline().split()[-1])
                self.report = self.output
                self.frame.configure(to=count)
                self.frame.set(count)
                self.render()
                return
            if self.image and self.image != self.pinned:
                self.image.unlink(missing_ok=True)
            self.image = self.output
            self.current_label = self.pending_label
            self.refresh()
        except (OSError, ValueError, IndexError, struct.error, tk.TclError) as error:
            self.status.set("Could not display the selection.")
            messagebox.showerror("RenderScene", str(error))

    def export(self, source):
        if self.job or not source:
            return
        path = filedialog.asksaveasfilename(defaultextension=source.suffix,
                                           initialfile=self.scene.stem + source.suffix)
        if path:
            shutil.copyfile(source, path)

    def save(self):
        self.export(self.image)

    def save_report(self):
        self.export(self.report)

    def close(self):
        if self.job and self.job.poll() is None:
            self.job.terminate()
            self.job.wait()
        self.stop_session()
        self.root.destroy()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scene", nargs="?", type=Path)
    parser.add_argument("--helper", type=Path)
    parser.add_argument("--wine", default="wine", help="Wine executable on Linux, using the current WINEPREFIX")
    args = parser.parse_args()
    if os.name != "nt" and not shutil.which(args.wine):
        parser.error("Select a Wine launcher with --wine")
    if os.name != "nt":
        args.wine = str(Path(shutil.which(args.wine)).absolute())
    root = tk.Tk()
    helper = args.helper or filedialog.askopenfilename(
        title="Select GTAIV.EFLC.FusionFix.exe", filetypes=[("DX12 helper", "*.exe")])
    if not helper:
        root.destroy()
        return
    with tempfile.TemporaryDirectory(prefix="RenderScene-") as folder:
        viewer = Viewer(root, Path(helper).resolve(), Path(folder), args.wine)
        if args.scene:
            root.after(100, lambda: viewer.open(args.scene))
        root.mainloop()


if __name__ == "__main__":
    main()
