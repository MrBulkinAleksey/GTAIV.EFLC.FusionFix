"""Browse local RenderScene recordings on Windows or Linux with Wine and DXR."""
import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

MODES = ("21 Hybrid", "22 Path tracing", "15 Static", "17 Albedo",
         "18 Normals", "19 Surface", "20 Motion")


def helper_path(path):
    if os.name == "nt":
        return str(path)
    # Wine prefixes normally expose the host filesystem through Z:.
    return "Z:" + str(path.resolve()).replace("/", chr(92))


def preview(path, box):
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
        data = bytearray(w * h * 3)
        for out_y, y in enumerate(range(0, height, step)):
            stream.seek(offset + y * width * 4)
            row = stream.read(width * 4)
            start = out_y * w * 3
            end = start + w * 3
            for channel in range(3):
                data[start + channel:end:3] = row[2 - channel::4 * step]
    return tk.PhotoImage(data=f"P6\n{w} {h}\n255\n".encode() + data, format="PPM")


class Viewer:
    def __init__(self, root, helper, folder, wine):
        self.launcher = [] if os.name == "nt" else [wine]
        self.root, self.helper, self.folder = root, helper, folder
        self.job = self.scene = self.image = self.report = self.overrides = None
        self.sequence = 0
        root.title("RenderScene · DX12")
        root.geometry("1120x760")
        root.minsize(840, 480)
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
        self.frame = tk.Scale(root, from_=1, to=1, orient="horizontal", label="Frame", resolution=1)
        self.frame.pack(fill="x", padx=8)
        self.status = tk.StringVar(value="Open a trusted local .ffscene recording.")
        ttk.Label(root, textvariable=self.status, padding=8).pack(side="bottom", fill="x")
        self.display = tk.Label(root, bg="#171b21", fg="#dbdde1", text="RenderScene")
        self.display.pack(expand=True, fill="both")

    def open(self, path=None):
        if self.job:
            return
        path = path or filedialog.askopenfilename(filetypes=[("Scene archive", "*.ffscene")])
        if not path:
            return
        self.scene = Path(path).resolve()
        self.image = self.report = self.overrides = None
        self.display.configure(image="", text="Reading scene…")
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
        self.render()

    def render(self):
        if self.job or not self.report:
            return
        history = self.history.get()
        if not history.isascii() or not history.isdigit() or not 0 <= int(history) <= 600:
            messagebox.showerror("History", "Use a value between 0 and 600.")
            return
        args = [self.mode.get().split()[0], str(self.frame.get()), history]
        if self.overrides:
            args.append(helper_path(self.overrides))
        self.launch("--scene-replay", ".bmp", *args)

    def launch(self, command, suffix, *args):
        self.sequence += 1
        self.output = self.folder / f"{self.sequence}{suffix}"
        self.status.set(f"{self.scene.name} · {command} {' '.join(args)}")
        try:
            cmd = [*self.launcher, str(self.helper), command, helper_path(self.scene), helper_path(self.output), *args]
            self.job = subprocess.Popen(cmd, cwd=self.helper.parent)
        except OSError as error:
            messagebox.showerror("Helper", str(error))
            return
        self.root.after(150, self.poll)

    def poll(self):
        if self.job.poll() is None:
            self.root.after(150, self.poll)
            return
        result, self.job = self.job.returncode, None
        try:
            if result or not self.output.exists():
                log = Path(str(self.output) + ".log")
                detail = log.read_text(errors="replace")[-1400:] if log.exists() else ""
                raise ValueError(f"Helper exit code {result}\n{detail}")
            if self.output.suffix == ".txt":
                with self.output.open(encoding="ascii") as report:
                    count = int(report.readline().split()[-1])
                self.report = self.output
                self.frame.configure(to=count)
                self.frame.set(count)
                self.render()
                return
            box = (max(1, self.display.winfo_width()), max(1, self.display.winfo_height()))
            photo = preview(self.output, box)
            self.display.configure(image=photo, text="")
            self.photo = photo
            if self.image:
                self.image.unlink(missing_ok=True)
            self.image = self.output
            self.status.set(self.status.get().replace("--scene-replay", "view / frame / history"))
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
