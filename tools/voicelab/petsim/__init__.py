"""The real pet (pet/src/pet.c) behind the firmware's MCP tools, for the voice lab.

    from petsim import Pet
    pet = Pet(age_days=2)          # hatched, a couple of days old
    pet.tools()                    # OpenAI-style schemas, as the device lists them (self.pet.* -> self_pet_*)
    pet.call("self_pet_feed", {"food": 1})  # -> the JSON string the device returns

The library is (re)built from pet/src/pet.c on import when missing or older than pet.c.
"""
import ctypes, json, os, subprocess, time

_HERE = os.path.dirname(os.path.abspath(__file__))
_PET = os.path.join(_HERE, "..", "..", "..", "pet")
_SO = os.path.join(_HERE, "libpetsim.dylib")
if not os.path.exists(_SO) or os.path.getmtime(_SO) < os.path.getmtime(os.path.join(_PET, "src", "pet.c")):
    subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-I" + os.path.join(_PET, "include"),
                    os.path.join(_HERE, "petsim.c"), os.path.join(_PET, "src", "pet.c"), "-o", _SO], check=True)
_LIB = ctypes.CDLL(_SO)


class _Info(ctypes.Structure):
    _fields_ = [("name", ctypes.c_char_p), ("label", ctypes.c_char_p), ("description", ctypes.c_char_p),
                ("arg_name", ctypes.c_char_p), ("arg_min", ctypes.c_int), ("arg_max", ctypes.c_int),
                ("arg2_name", ctypes.c_char_p), ("arg2_min", ctypes.c_int), ("arg2_max", ctypes.c_int)]


_LIB.sim_new.restype = ctypes.c_void_p
_LIB.sim_new.argtypes = [ctypes.c_char_p, ctypes.c_longlong, ctypes.c_uint, ctypes.c_int]
_LIB.sim_update.argtypes = [ctypes.c_void_p, ctypes.c_longlong]
_LIB.sim_do.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_longlong,
                        ctypes.c_char_p, ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
_LIB.sim_status.argtypes = [ctypes.c_void_p, ctypes.c_longlong, ctypes.c_char_p, ctypes.c_int]
_LIB.sim_info.restype = ctypes.POINTER(_Info)
_LIB.sim_info.argtypes = [ctypes.c_int]

# Same text as the firmware (pet_display.cc RegisterMcpTools).
STATUS_DESC = ("Get my status (I am the CaccaGotchi): mood, hunger, thirst, health, whether I "
               "need the potty, and my last poop's Bristol type. Check it before saying how I feel, "
               "and right after waking up: just_happened, when present, is what my owner just did "
               "to me from the menu, so react to it.")


class Pet:
    def __init__(self, age_days=2, seed=7, italian=True, name="CaccaGotchi"):
        self.now = int(time.time()) - int(age_days * 86400)
        self.p = _LIB.sim_new(name.encode(), self.now, seed, 0 if italian else 1)
        self.actions = {}
        for a in range(_LIB.sim_count()):
            i = _LIB.sim_info(a).contents
            self.actions["self_pet_" + i.name.decode()] = (a, i)
        # Live through its first days hour by hour, looked after every few hours (it dies of
        # neglect otherwise), then left alone for the last few hours so it has needs to talk about.
        end = int(time.time()); h = 0
        while self.now < end:
            self.now = min(self.now + 3600, end); h += 1
            _LIB.sim_update(self.p, self.now)
            if h % 3 == 0 and end - self.now > 5 * 3600:
                for name, args in (("self_pet_feed", {"food": 0}), ("self_pet_feed", {"food": 1}),
                                   ("self_pet_drink", {}), ("self_pet_potty", {}), ("self_pet_flush", {}),
                                   ("self_pet_play", {"won": 3}), ("self_pet_medicine", {})):
                    self.call(name, args)

    def tools(self):
        out = []
        for name, (_, i) in self.actions.items():
            props, req = {}, []
            if i.arg_name:
                props[i.arg_name.decode()] = {"type": "integer", "minimum": i.arg_min, "maximum": i.arg_max}
                req.append(i.arg_name.decode())
            if i.arg2_name:  # optional, as in the firmware
                props[i.arg2_name.decode()] = {"type": "integer", "minimum": i.arg2_min, "maximum": i.arg2_max}
            out.append({"type": "function", "function": {"name": name, "description": i.description.decode(),
                        "parameters": {"type": "object", "properties": props, "required": req}}})
        out.append({"type": "function", "function": {"name": "self_pet_get_status", "description": STATUS_DESC,
                    "parameters": {"type": "object", "properties": {}, "required": []}}})
        return out

    def status(self):
        buf = ctypes.create_string_buffer(512)
        _LIB.sim_status(self.p, self.now, buf, 512)
        return buf.value.decode()

    def call(self, name, args):
        if name == "self_pet_get_status":
            return self.status()
        if name not in self.actions:
            return json.dumps({"error": f"unknown tool {name}"})
        a, i = self.actions[name]
        arg = int(args.get(i.arg_name.decode(), 0)) if i.arg_name else 0
        arg2 = int(args.get(i.arg2_name.decode(), 0)) if i.arg2_name else 0
        msg = ctypes.create_string_buffer(128); bristol = ctypes.c_int(0)
        st = _LIB.sim_do(self.p, a, arg, arg2, self.now, msg, 128, ctypes.byref(bristol))
        out = {"ok": st == 0, "pet_says": msg.value.decode()}
        if bristol.value:
            out["bristol"] = bristol.value
        return json.dumps(out, ensure_ascii=False)
