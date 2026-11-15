# 2026-11-14T19:34:44.226324652
import vitis

client = vitis.create_client()
client.set_workspace(path="sdk")

platform = client.get_component(name="platform_tx")
status = platform.remove_boot_bsp()

status = platform.generate_boot_bsp(target_processor="psu_cortexa53_0")

status = platform.build()

advanced_options = client.create_advanced_options_dict(dt_overlay="0")

platform = client.create_platform_component(name = "platform_tx_linux",hw_design = "$COMPONENT_LOCATION/../../build/aurora_cam_zcu104_tx/zcu104_tx_wrapper.xsa",os = "linux",cpu = "psu_cortexa53",domain_name = "linux_psu_cortexa53",is_pmufw_req = True,advanced_options = advanced_options)

platform = client.get_component(name="platform_tx_linux")
status = platform.build()

client.delete_component(name="platform_tx_linux")

advanced_options = client.create_advanced_options_dict(user_dtsi="/home/dhkim/work/sfp-cam-hycu/aurora_cam_z7015/sdk/system-user.dtsi",dt_overlay="0")

platform = client.create_platform_component(name = "platform_linux_tx",hw_design = "$COMPONENT_LOCATION/../../build/aurora_cam_zcu104_tx/zcu104_tx_wrapper.xsa",os = "linux",cpu = "psu_cortexa53",domain_name = "linux_psu_cortexa53",is_pmufw_req = True,advanced_options = advanced_options)

platform = client.get_component(name="platform_linux_tx")
status = platform.build()

client.delete_component(name="platform_linux_tx")

advanced_options = client.create_advanced_options_dict(user_dtsi="/home/dhkim/work/sfp-cam-hycu/aurora_cam_z7015/sdk/system-user.dtsi",dt_overlay="0")

platform = client.create_platform_component(name = "platform_tx_linux",hw_design = "$COMPONENT_LOCATION/../../build/aurora_cam_zcu104_tx/zcu104_tx_wrapper.xsa",os = "linux",cpu = "psu_cortexa53",domain_name = "linux_psu_cortexa53",is_pmufw_req = True,advanced_options = advanced_options)

platform = client.get_component(name="platform_tx_linux")
status = platform.build()

status = platform.update_hw(hw_design = "$COMPONENT_LOCATION/../../build/aurora_cam_zcu104_tx/zcu104_tx_wrapper.xsa")

status = platform.build()

vitis.dispose()

