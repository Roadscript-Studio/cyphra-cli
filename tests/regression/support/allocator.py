"""Whether the executable under test lets the tests replace its allocator.

AddressSanitizer brings its own, so faults cannot be injected into one built with it and its allocations cannot be
counted. This is read from the executable itself, never from the environment or an option, so that nothing can be
skipped for a build that is not instrumented. The summary counts, apart from the checks that ran: assertions not
evaluated at all, assertions of which only the half that does not depend on allocations was checked (that half is among
the checks that ran), and whole allocation sweeps that could not take place."""
import subprocess


def has_address_sanitizer(binary):
    linked = subprocess.run(["otool", "-L", str(binary)], check=True, capture_output=True, text=True).stdout
    return "libclang_rt.asan" in linked


class Checks:
    def __init__(self, check):
        self.check = check
        self.sanitized = False
        self.skipped = []
        self.partial = []
        self.sweeps = []

    def use(self, binary):
        self.sanitized = has_address_sanitizer(binary)

    def allocator(self, counted, what, context="", otherwise=None):
        """An assertion about allocations. `otherwise` is the part of it that does not depend on them, which is checked
        in every build."""
        if not self.sanitized:
            self.check(counted and (otherwise is None or otherwise), what, context)
            return
        if otherwise is None:
            self.skipped.append(what)
        else:
            self.partial.append(what)
            self.check(otherwise, f"{what} (apart from the allocations)", context)

    def process_size(self, sized, what, context="", otherwise=None):
        """The same for an assertion that assumes the size of an uninstrumented process."""
        self.allocator(sized, what, context, otherwise)

    def sweep(self, name):
        """A run that fails one allocation after another: without the injected allocator it has nothing to fail."""
        if self.sanitized:
            self.sweeps.append(name)

    def summary(self):
        if not self.sanitized:
            return ""
        parts = [f"{len(self.skipped)} skipped", f"{len(self.partial)} in part"]
        if self.sweeps:
            parts.append(f"{len(self.sweeps)} sweeps not run")
        return "; " + ", ".join(parts) + " (ASan)"
