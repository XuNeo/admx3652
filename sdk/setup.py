"""Include the locally built frontend in wheels; Node is build-time only."""
from pathlib import Path
import shutil
from setuptools import setup
from setuptools.command.build_py import build_py


class BuildWithFrontend(build_py):
    def run(self):
        super().run()
        source = Path(__file__).parent / 'frontends' / 'dist'
        if source.is_dir():
            shutil.copytree(source, Path(self.build_lib) / 'dvm_web' / 'static', dirs_exist_ok=True)


setup(cmdclass={'build_py': BuildWithFrontend})
