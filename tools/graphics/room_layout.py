"""Where the VR theater room's models stand. Metres: x to the viewer's right, y up from the FLOOR (the floor is 1.2 m
below the viewer's eyes), z behind the viewer (the screen is ahead, at -z). A model's front is +z, so yaw 180 faces
the screen, yaw 90 faces +x (into the room from the left wall) and yaw -90 faces -x (from the right wall).

anchor: 1 x measured from the left wall, 2 from the right wall (inwards negative), 4 z from the back wall (the one
behind the screen), 8 from the rear wall (inwards negative). The room is one size (below): the packer puts the walls in,
bakes the light and writes the pack.
ground: the piece's lowest point is put at y after pitch and roll (a guitar leaning on a wall).
"""
from collections import namedtuple

Piece = namedtuple("Piece", "mesh x y z yaw scale anchor pitch roll ground", defaults=(0, 1.0, 0, 0, 0, False))
Light = namedtuple("Light", "pos color falloff anchor", defaults=(0,))

EYE = 1.2  # the eyes' height over the floor
SHELF_TOP = 0.219  # Shelf_08's plank above its origin (the model stands on its lowest point, -0.1316: 0.0875 + 0.1316)

LEFT, RIGHT, BACK, REAR = 1, 2, 4, 8
DOOR = "Doorway by Kenney - NjrIKzZLYv"  # a closed door in its frame, 0.49 x 1.0 m, its origin at one jamb


# the left wall's doorway: the model (0.486 x 1.0095 x 0.0891, its door leaf 0.0243 to 0.0648 deep) at scale 2, sunk so
# that the leaf's face is the wall's and the frame stands 4.8 cm out of it; the hole in the wall is the frame's outline
# less "inset" all round (the wall overlaps the frame's trim, so no gap shows)
DOORWAY = dict(z0=-3.65, width=0.972, height=2.019, depth=0.1296, inset=0.02)


def p(mesh, x, y, z, yaw=0, scale=1.0, anchor=0, pitch=0, roll=0, ground=False):
    return Piece(mesh, x, y, z, yaw, scale, anchor, pitch, roll, ground)


PIECES = [
    # the armchair the viewer sits in, close to the rear wall, and what is round it
    p("Armchair_18", 0, 0, 0.15, 180),
    p("Coffee_Table_03", 0, 0, -1.2, 0),
    p("can_009", 0.2, 0.42, -1.05, 0),
    p("plate_001", 0.0, 0.42, -1.33, 15),
    p("cheesecake_001", 0.0, 0.425, -1.33, 160),
    p("GameConsole_01", -0.22, 0.42, -0.98, 20),
    # the right wall: the bookcase with its books and a flower pot on the shelves (tops 0.52, 0.86, 1.2), the big plant
    # by it in front of the window's curtain, a shelf with a plushie and a flower
    p("Closet_01", 0.0, 0, -0.5, -90, 1.0, RIGHT | REAR),
    p("Book_03", -0.15, 0.86, -0.55, -90, 0.7, RIGHT | REAR),
    p("Plants_05", -0.2, 1.2, -0.4, -90, 1.0, RIGHT | REAR),
    p("Plants_19", -0.5, 0, -1.35, 0, 0.5, RIGHT | REAR),
    p("Shelf_08", 0.0, 1.0, 0.9, -90, 1.0, RIGHT | BACK),
    p("Rabbit_01", -0.2, 1.0 + SHELF_TOP, 0.735, -39, 0.85, RIGHT | BACK),
    p("DwarfChin_Mature", -0.2, 1.0 + SHELF_TOP, 1.2, 0, 0.6, RIGHT | BACK),
    # the left wall: the pink loveseat where a fireplace was, the floor lamp in the corner behind the armchair
    p("Couch_11", 0.4, 0, -1.2, 90, 1.0, LEFT),
    # the koala sitting upright on the loveseat's seat, a little off its centre towards the armchair
    p("Koala_01", 0.45, 0.345, -1.0, 90, 1.05, LEFT),
    p("Light_05", 0.45, 0, -0.45, 0, 1.0, LEFT | REAR),
    # the door in the left wall on the screen's side of the loveseat, sunk into the wall (the model's origin is at a jamb,
    # so the doorway runs 0.97 m from z; the room's setting leaves it out, and a patch of wall fills the hole)
    p(DOOR, -DOORWAY["depth"], 0, DOORWAY["z0"], 90, 2.0, LEFT),
    # the red topped table at the armchair's right hand, with a coffee and books
    p("Kitchen_D_06", 0.95, 0, 0.05, 0, 0.7),
    p("coffee_005", 0.95, 0.525, -0.07, 0, 1.0),
    p("Book_08", 0.95, 0.525, 0.17, 110, 0.9),
]

# models outside the right wall's window (none now: the towers are boxes in the window's shader, vulkan.cpp City());
# not baked, drawn at a flat moonlight
OUTSIDE_NAMES = ()
OUTSIDE = []

# the room: walls at x +-R, the back wall (behind the screen) and the rear wall (behind the armchair) at z, the floor
# and ceiling at y, all from the eyes. The screen is drawn at 3 m, 3.2 m wide, whatever else it is set to: in the room
# the screen's distance and width are held to what the walls and the baked light allow (vulkan.cpp)
R, ZB, ZR, FLOOR, CEIL = 2.8, -3.9, 0.75, -EYE, 1.5
SCREEN_DIST, SCREEN_WIDTH, SCREEN_HEIGHT = 3.0, 3.2, 1.8
WINDOW = dict(z0=-2.1, z1=-0.7, y0=-0.45, y1=0.75)  # a hole in the right wall

# the lights the room is baked with (radiometric, arbitrary units; the renderer's exposure takes it from there)
LAMP = dict(pos=(-R + 0.45, 1.45 - EYE, ZR - 0.45), color=(1.0, 0.62, 0.30), intensity=2.4, radius=0.07)
SCREEN_RADIANCE = 0.6          # of the screen channel, scaled at run time by the colour on the screen
WINDOW_SKY = (0.05, 0.08, 0.18)  # the night sky's radiance seen through the window
MOON_DIR = (0.8, 0.42, 0.1)    # toward the moon
MOON_IRRADIANCE = (0.30, 0.38, 0.62)
CEILING_FILL = (0.022, 0.018, 0.014)  # a dim fill from the ceiling, for the rest of the room (the room has a lamp light)

# loose parts of a model moved up (m), counting its separate meshes from the lowest: Book_08's books sink into one another
LIFT = {"Book_08": [0.0, 0.006, 0.018]}

# the models' gloss (0 matte to 3): one level a model
GLOSS = {DOOR: 1, "Armchair_18": 1, "Couch_11": 1, "Coffee_Table_03": 2, "can_009": 3, "plate_001": 3, "cheesecake_001": 1,
         "coffee_005": 2, "GameConsole_01": 2, "Kitchen_D_06": 1, "Light_05": 1, "Closet_01": 1, "Shelf_08": 1,
         "bowl_001": 2, "Book_08": 1, "Book_03": 1, "DwarfChin_Mature": 2,
         "Plants_05": 2, "Plants_19": 2}
