import re
from string import Template


def additions(stage):
    defaults = {}
    result = []
    for line in stage:
        if line.startswith("ARG "):
            name, value = line[4:].split("=", 1)
            if name not in ("CA_CERTIFICATES_VERSION", "CA_CERTIFICATES_URL", "CA_CERTIFICATES_SHA256"):
                raise ValueError(f"Unexpected base image build argument: {name}")
            if not re.fullmatch(r"[A-Za-z0-9_./:${}-]+", value):
                raise ValueError(f"Expected a single unquoted download pin: {line}")
            defaults[name] = Template(value).substitute(defaults)
        elif line.startswith("ENV ") and "CA_CERTIFICATES_" in line:
            raise ValueError(f"Environment shadows the download pin: {line}")
        elif line.startswith("ADD "):
            result.append(Template(line).substitute(defaults))
        elif line.startswith("COPY "):
            result.append(line)
    return result
