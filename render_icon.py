"""Regenerate the Windows icon from its SVG master. Optional build tool: PySide6."""
import struct
from pathlib import Path
from PySide6.QtCore import QBuffer, QIODevice
from PySide6.QtGui import QImage, QPainter
from PySide6.QtSvg import QSvgRenderer

root = Path(__file__).resolve().parent
svg = QSvgRenderer(str(root / "QuickDrawer.svg"))
if not svg.isValid():
    raise ValueError("Invalid SVG icon")

images = []
for size in (16, 20, 24, 32, 40, 48, 64, 128, 256):
    surface = QImage(size, size, QImage.Format.Format_ARGB32_Premultiplied)
    surface.fill(0)
    painter = QPainter(surface)
    painter.setRenderHint(QPainter.RenderHint.Antialiasing)
    svg.render(painter)
    painter.end()
    buffer = QBuffer()
    buffer.open(QIODevice.OpenModeFlag.WriteOnly)
    if not surface.save(buffer, "PNG"):
        raise OSError("Could not render the icon")
    images.append((size, bytes(buffer.data())))

offset = 6 + 16 * len(images)
with (root / "QuickDrawer.ico").open("wb") as icon:
    icon.write(struct.pack("<HHH", 0, 1, len(images)))
    for size, png in images:
        icon.write(struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(png), offset))
        offset += len(png)
    for _, png in images:
        icon.write(png)
