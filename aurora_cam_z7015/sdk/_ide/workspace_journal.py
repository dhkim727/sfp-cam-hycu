# 2026-12-11T19:01:14.551433728
import vitis

client = vitis.create_client()
client.set_workspace(path="sdk")

comp = client.get_component(name="app_rx")
status = comp.import_files(from_loc="$COMPONENT_LOCATION/../../../../../Downloads", files=["z7015_rx_fw.c"], is_skip_copy_sources = False)

comp.build()

vitis.dispose()

