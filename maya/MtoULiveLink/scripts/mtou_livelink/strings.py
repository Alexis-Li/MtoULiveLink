# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Chinese interface and diagnostic text for the Maya component."""

REALTIME_STAGE_LABELS = (
    ("inputs", "角色输入检查"),
    ("matrices_curves", "骨骼矩阵与表情读取"),
    ("compare", "姿势变化检查"),
    ("time", "Maya 帧时间读取"),
    ("encoding", "姿势封包"),
    ("enqueue", "等待发送入队"),
    ("sample_total", "采样总耗时"),
    ("send", "发送耗时"),
)


CACHE_SINGLE_FRAME_LIMIT = (
    "单帧缓存数据超过 32 MiB，尚未采样",
    "请减少传输的骨骼或 BlendShape 数量后重新捕获。")


DIAGNOSTICS = {
    "PROTOCOL_VERSION_MISMATCH": (
        "连接失败 · 插件协议版本不匹配",
        "请从同一发行包重新安装两端组件，重启 Maya 和 UE 后连接。"),
    "UNREAL_NOT_REACHABLE": (
        "无法连接 Unreal Editor",
        "请确认 UE 已启动、MtoU_LiveLink 已启用，并检查 54321 端口。"),
    "SECOND_CLIENT_REJECTED": (
        "Unreal 已连接另一个 Maya",
        "请先断开另一个 Maya 会话，再重新连接。"),
    "NO_BINDING_ACTOR": (
        "UE 关卡中没有 MtoU Binding Actor",
        "请在 UE 中将当前服装的 Binding 拖入关卡后重试。"),
    "MULTIPLE_BINDING_ACTORS": (
        "UE 关卡中有多个 MtoU Binding Actor",
        "请在 UE 选中目标 Binding Actor，在细节面板的“Maya 对象配对”中点“配对为主角色”，再连接。"),
    "INVALID_BINDING": (
        "UE Binding 资产无效",
        "请确认 Binding 已指定有效的 Skeletal Mesh。"),
    "SKELETON_MISMATCH": (
        "骨架与 Unreal Skeletal Mesh 不匹配",
        "请按 UE 详情检查首个未映射路径、父级与导入改名候选；"
        "确认资产确实不一致后再重新导出或导入。"),
    "BLENDSHAPE_MISMATCH": (
        "BlendShape 不完全匹配，连接可用但表情可能不完整",
        "请查看详情中 Maya 和 UE 各自缺少的名称，并确认 UE 服装是否正确。"),
    "NO_VISIBLE_SKINNED_MESH": (
        "没有找到可见的蒙皮网格",
        "请确认 Display 控制器已选择正确服装，并检查角色、头发和服装的显示状态。"),
    "INVALID_FRAME_RATE": (
        "Maya 场景帧率不受支持",
        "请将 Maya Time Unit 设置为 1–60 fps 范围内的动画帧率。"),
    "CAPABILITY_NOT_NEGOTIATED": (
        "当前连接不支持这项功能",
        "请确认 Maya 和 Unreal 两端都支持这项功能，再重新连接。"),
    "INVALID_MESSAGE": (
        "Maya 与 UE 的传输数据无效",
        "请从同一发行包安装两端组件并重启 Maya 和 UE；若仍失败，请复制完整诊断。"),
    "STREAM_INTERRUPTED": (
        "Live Link 连接已中断",
        "请确认 UE 仍在运行且 Binding Actor 有效，然后重新连接。"),
    "SUBJECT_CHANGED": (
        "连接对象已变更，连接已停止",
        "请确认当前 Maya 角色和 UE 目标，然后手动连接。"),
    "RESTART_TIMEOUT": (
        "自动重新连接超时，连接已停止",
        "请查看诊断中的等候阶段，然后手动连接。"),
    "RESTART_CANCELLED": (
        "已取消自动重新连接",
        "请确认角色和目标。如果在 UE 刷新了预览，请等刷新成功后回到 Maya 点击「连接」。"),
    "SAMPLING_FAILED": (
        "Maya 动画采样失败",
        "请检查骨架、BlendShape 和当前服装是否在连接期间被修改。"),
    "BIND_POSE_INVALID": (
        "无法读取可靠的 Maya 绑定姿势",
        "请检查绑定矩阵是否包含非有限值、不可逆矩阵，或存在无法可靠决胜的冲突。"),
    "INCOMPLETE_SKELETON": (
        "角色骨架存在未能发布的关节分支",
        "请检查详情中的首个缺失关节路径及原因；只有 joint 与通向关节的 transform"
        "才能发布，中间出现其他类型节点时请整理绑定后重试。"),
    "INTERNAL_ERROR": (
        "MtoU_LiveLink 发生内部错误",
        "请复制完整诊断并重新启动连接。"),
    "ROLE_SETUP_FAILED": (
        "角色设置未完成",
        "请查看诊断详情，检查根骨骼和 Display 控制器后重试。"),
    "INVALID_CHARACTER_ROOT": (
        "需要一个角色变形根骨骼",
        "请只选中一个角色的变形根骨骼，再点“连接”或“设置角色”。"),
    "INVALID_SECONDARY_ROOT": (
        "需要一个副对象变形根骨骼",
        "请只选中副对象的一个变形根骨骼，可同时选中它的 Display 控制器。"),
    "PRIMARY_ROOT_OVERLAP": (
        "主角色和副对象的骨骼层级重叠",
        "请选择与副对象骨骼层级独立的变形根骨骼，再点“设置角色”。"),
    "SECONDARY_ROOT_OVERLAP": (
        "副对象和主角色的骨骼层级重叠",
        "请选择与主角色骨骼层级独立的变形根骨骼，再点“设为副对象”。"),
    "DISPLAY_ROOT_REQUIRED": (
        "尚未设置角色",
        "请先选中角色的变形根骨骼并点击“设置角色”。"),
    "DISPLAY_SELECTION_REQUIRED": (
        "需要选中一个 Display 控制器",
        "请只选中一个 Display 控制器，再点“设置 Display 控制器”。"),
    "INVALID_DISPLAY": (
        "无法使用所选的 Display 控制器",
        "请检查诊断中的节点路径，选择角色组内与根骨骼同命名空间的 Display 控制器。"),
    "DISPLAY_ENUM_MISSING": (
        "所选控制器没有服装属性",
        "请选择带有 Clothes 选项的枚举属性的 Display 控制器。"),
    "AMBIGUOUS_DISPLAY_ATTRIBUTE": (
        "找到多个服装属性",
        "请在“选择服装属性”窗口中选择用来标识服装的属性。"),
    "INVALID_DISPLAY_ATTRIBUTE": (
        "所选服装属性已失效",
        "请重新设置 Display 控制器并选择带有 Clothes 选项的枚举属性。"),
    "BONE_NAME_REMAP": (
        "UE 已自动映射重名骨骼",
        "连接可用；建议后续统一 Maya 与 UE 的骨骼名称，并保留本次映射详情。"),
    "PAIRING_REQUIRED": (
        "UE 尚未配对角色",
        "请在 UE 选中目标 Binding Actor，在细节面板的“Maya 对象配对”中分别配对主角色和副对象。"),
    "TARGET_UNKNOWN": (
        "UE 配对目标已不存在",
        "请确认 Binding Actor 仍在关卡中且未被删除或卸载，然后重新配对。"),
    "ANCHOR_MISMATCH": (
        "副对象与主角色在 UE 中的放置不一致",
        "请将主角色的角色坐标切换为关卡坐标，或对齐两个绑定 Actor 的位置、旋转和缩放。"),
    "OBJECT_SET_UNSUPPORTED": (
        "当前操作只支持单个角色",
        "缓存播放和模型工作流只支持主角色；请先在连接页选择“只看主角色”。"),
    "MODE_CONFLICT": (
        "无法切换时间控制",
        "请先结束当前操作，再重试。"),
    "CACHE_NOT_CLEARED": (
        "缓存播放尚未清除",
        "请先在“预览”页选择“实时”，等 UE 清除缓存后再试。"),
    "SET_REVISION_STALE": (
        "连接中的角色已变化",
        "请确认角色设置并重新连接。"),
    "RESOURCE_LIMIT": (
        "待发送的数据过多",
        "请等待当前操作完成后再重试。"),
    "SEQUENCE_RATE_MISMATCH": (
        "Maya 和 UE 序列的帧率不一致",
        "请将 Maya 的帧率调整为序列的显示帧率，再开始联动。"),
    "SEQUENCE_UNAVAILABLE": (
        "当前 UE 序列不可用",
        "请打开关卡序列，确认透视视口允许电影控制。若已隔离子序列，请返回根序列或关闭隔离。"),
    "SEQUENCE_TARGET_INVALID": (
        "请检查 UE 中的替换角色",
        "请在 UE 的 MtoU 面板里重新选择要替换的角色。"),
    "SEQUENCE_USER_CONTROL": (
        "已停止跟随，UE 正在控制序列",
        "请停止在 UE 中拖动、播放或手动控制视口，再点击“开始联动”。"),
    "SEQUENCE_EVALUATION_FAILED": (
        "UE 无法显示当前序列帧",
        "请检查当前帧是否在镜头范围内，确认 UE 的关卡视口可用。"),
    "CAMERA_PACKAGE_TOO_LARGE": (
        "相机包过大，无法直接更新",
        "请从 UE 导出相机包，再从文件导入。"),
    "CAMERA_UPDATE_EXPIRED": (
        "场景或相机已变化，本次更新已取消",
        "请核对当前序列、相机、帧率和渲染设置，再点击“更新相机”。"),
    "CAMERA_UPDATE_BUSY": (
        "请先停止 Maya 播放或缓存捕获",
        "停止后再点击“更新相机”。"),
    "CACHED_PLAYBACK_NOT_READY": (
        "缓存播放需要已连接的 Unreal",
        "请先完成角色设置并连接 Unreal，再进入缓存播放。"),
    "CACHED_PLAYBACK_NO_CACHE": (
        "没有可上传的缓存",
        "请先捕获当前 Maya 播放范围或自定义范围。"),
    "CACHED_PLAYBACK_SPACE": (
        "临时磁盘空间不足",
        "请缩短 Playback Range 或清理当前用户的临时磁盘空间后重试。"),
    "CACHED_PLAYBACK_CANCELLED": (
        "缓存捕获已取消",
        "已删除未完成缓存并恢复到实时预览。"),
    "CACHED_PLAYBACK_INCOMPATIBLE": (
        "缓存与当前角色快照不兼容",
        "请为当前角色和服装重新捕获缓存。"),
    "CACHED_UPLOAD_FAILED": (
        "缓存上传被 Unreal 拒绝",
        "Unreal 已丢弃未完成的缓存；请重新捕获后再试。"),
    "CACHED_UPLOAD_TIMEOUT": (
        "Unreal 未在时限内确认缓存上传",
        "已恢复实时预览，连接保持。请再次切换到“缓存播放”并点击“捕获并上传”。"),
    "CACHED_UPLOAD_INTERRUPTED": (
        "缓存上传未能完成",
        "已恢复实时预览，连接保持。请再次切换到“缓存播放”并点击“捕获并上传”。"),
    "CACHED_PLAYBACK_FRAME_LIMIT": (
        "捕获范围超过 20,000 帧，尚未采样",
        "请缩短捕获范围后重试。"),
    "CACHED_PLAYBACK_PAYLOAD_LIMIT": (
        "缓存数据总量超过 1 GiB，尚未采样",
        "请缩短捕获范围后重试。"),
    "CACHED_PLAYBACK_PERFORMANCE": (
        "缓存回放跟不上捕获帧率，已停止",
        "已完整保留缓存；请关闭占用性能的程序后在 UE 中再次播放。"),
    "CACHED_PLAYBACK_CAPTURE_RANGE": (
        "捕获范围无效",
        "请输入整数开始和结束帧，结束帧不得早于开始帧。"),
    "PREVIEW_NOT_READY": (
        "模型预览尚未生成，无法连接模型工作流",
        "请在 UE 的绑定 Actor 细节面板点击「刷新预览」，完成后回到 Maya 点击「连接」。"),
    "PREVIEW_BUILD_FAILED": (
        "模型预览生成失败",
        "请按完整诊断修复输入，在 UE 点击「刷新预览」，成功后回到 Maya 点击「连接」。"),
    "PREVIEW_MORPH_MISMATCH": (
        "Maya 与模型预览的 BlendShape 没有交集",
        "请确认当前服装与 UE Binding 一致并重新生成预览；也可关闭“传递 BS”进行仅骨骼对比。"),
    "PREFERENCES_READ_FAILED": (
        "无法读取场景偏好",
        "已使用默认设置。重新设置后会保存到 Maya 用户偏好。"),
    "PREFERENCES_WRITE_FAILED": (
        "无法保存场景偏好",
        "当前设置仍可使用。请检查 Maya 用户偏好目录的写入权限。"),
    "SHOT_PACKAGE_SCHEMA_UNSUPPORTED": (
        "相机包版本不受支持",
        "请用同一发行版本的 UE 插件重新导出，再选择新导出的相机包。"),
    "SHOT_PACKAGE_MISSING_FIELD": (
        "相机包缺少必填信息",
        "请从 UE 重新导出并复制完整相机包。"),
    "SHOT_PACKAGE_INVALID_FIELD": (
        "无法读取相机包，或包内数据无效",
        "请选择导出目录或其中的 shot_package.json；如附带场景，请保留同目录中的 scene.fbx。"),
    "SHOT_PACKAGE_DUPLICATE_SHOT": (
        "相机包中有重复的镜头标识",
        "请检查 UE 序列的镜头切换，再重新导出。"),
    "SHOT_PACKAGE_NON_CONTIGUOUS_FRAMES": (
        "相机包没有完整覆盖序列播放范围",
        "请检查 UE 序列中的镜头切换是否覆盖每一帧，再重新导出。"),
    "SHOT_PACKAGE_ORTHOGRAPHIC_CAMERA": (
        "相机包包含正交相机",
        "请在 UE 中改用透视相机，再重新导出。"),
    "SHOT_IMPORT_CHANGED": (
        "相机包或 Maya 场景已变化，未导入",
        "请重新选择相机包并核对导入设置。"),
    "SHOT_IMPORT_UNSUPPORTED_FPS": (
        "Maya 无法使用相机包的帧率",
        "请在 UE 中选用 Maya 支持的序列显示帧率，再重新导出。"),
    "SHOT_IMPORT_UNSUPPORTED_SCENE_UNIT": (
        "当前 Maya 场景的线性单位不是厘米",
        "请在使用厘米的 Maya 场景中导入相机包。"),
    "SHOT_IMPORT_SCENE_CONFLICT": (
        "相机包与当前场景中的相机组或显示层冲突",
        "请在完整诊断中查看冲突项目，或在新的 Maya 场景中导入。"),
    "SHOT_IMPORT_SCENE_MODIFIED": (
        "场景中有需要保护的节点、连接或锁定设置",
        "请查看完整诊断，保留需要的内容后再操作。"),
    "SHOT_IMPORT_FBX_FAILED": (
        "无法导入相机包附带的场景 FBX",
        "请确认 Maya 的 FBX 插件可用，并从 UE 重新导出完整相机包。"),
    "SHOT_IMPORT_APPLY_FAILED": (
        "Maya 未能写入相机包或场景设置",
        "请查看完整诊断中 Maya 报告的原因。"),
    "SHOT_IMPORT_ROLLBACK_FAILED": (
        "Maya 未能完全恢复操作前的场景状态",
        "保存前请查看完整诊断并核对当前相机、附带场景和场景设置。"),
    "PREFERENCES_ROLE_MISSING": (
        "此场景有角色设置需要重设",
        "确认绑定引用已加载，或在连接页重新设置根骨骼或 Display 控制器。"),
}


SHOT_APPROXIMATIONS = {
    "post_process_and_lens_distortion": "后期处理和镜头畸变",
    "depth_of_field_look": "景深观感（Maya 视口默认关闭景深）",
    "far_clip_default": "远裁剪使用默认值（100000 cm）",
    "camera_shake": "相机抖动",
    "overscan": "画框扩展",
    "off_center_projection": "非中心投影",
    "camera_cut_blend": "镜头切换混合",
    "constrained_letterbox": "宽高比约束产生的留边",
}


SCENE_ERROR_DETAILS = {
    "root_node_invalid": "未找到有效的变形根骨骼：{path}",
    "display_node_unresolved": "无法唯一找到 Display 控制器：{path}",
    "display_parent_missing": "所选形状没有变换节点作为父级：{path}",
    "display_node_type": "所选节点不属于可用的 Display 控制器：{path}",
    "display_group_mismatch": (
        "Display 控制器与根骨骼不在同一个角色组内。\n控制器：{path}\n根骨骼：{root}"),
    "display_namespace_mismatch": (
        "Display 控制器与根骨骼的命名空间不一致。\n控制器：{path}\n根骨骼：{root}"),
    "display_enum_missing": "控制器：{path}",
    "display_attribute_invalid": "服装属性：{path}.{attribute}",
}



LEGAL_TITLE = "关于 MtoU Live Link"
_LEGAL_TEXT = (
    "MtoU Live Link {0}\n"
    "版权所有 (C) 2026 Alexis-Li\n"
    "https://github.com/Alexis-Li/MtoULiveLink\n\n"
    "本程序是自由软件，你可以按 GNU 通用公共许可证第 3 版以及 NOTICE 中的附加条款"
    "再分发和修改。\n"
    "本程序不提供任何担保。\n\n"
    "查看许可证：发行包中的 LICENSE 和 NOTICE，或 "
    "https://www.gnu.org/licenses/gpl-3.0.html"
)



def legal_text(version):
    return _LEGAL_TEXT.format(version)


TEXT = {
    # Operation state and disabled actions
    "model_realtime_only": "模型工作流只提供实时预览。",
    "role_and_connection_required": "核对角色后连接 Unreal。首次连接只需选中一个变形根骨骼。",
    "cache_no_secondary": "缓存播放只支持单个角色，请在连接页选择“只看主角色”。",
    "cache_leave_sequence": "请先结束 Sequence 联动。",
    "cache_wait_capture": "等待捕获或上传完成，也可直接取消。",
    "set_role_first": "请先设置角色。",
    "no_duplicate_bones": "当前角色没有重名骨骼。",
    "animation_always_passes_blendshapes": "动画工作流始终传递 BlendShape。",
    "cap_requires_realtime": "返回实时预览后可调整传输上限。",
    "realtime_unavailable": "请先结束联动或等待缓存操作完成。",
    "range_unavailable": "模型工作流不捕获缓存，捕获时无法改范围。",
    "capture_requires_cached": "先连接 Unreal 并进入缓存播放。",
    "upload_requires_retention": "仅可重传上次完整且兼容的捕获。",
    "cancel_requires_capture": "仅在捕获或上传过程中可取消。",
    "cache_requires_role": "请先完成角色设置并连接 Unreal。",
    "cache_single_character": "缓存播放只支持单个角色。",
    "cache_remove_secondary": "在连接页选择“只看主角色”后，再进入缓存播放。",
    "capability_unavailable": "当前连接不支持这项功能",
    "cache_entered": "缓存播放：实时采样已暂停，点击“捕获并上传”",
    "connected_realtime": "已连接：UE 显示实时姿势",
    "disconnected": "未连接",
    "cache_preparing": "准备捕获缓存…",
    "cache_capturing": "正在捕获 {0}/{1} 帧",
    "cache_uploading": "正在上传 {0}/{1} 帧",
    "cache_ready": "缓存已就绪，请在 Unreal 中开始播放",
    "cache_replaying": "缓存播放 {0}/{1} 帧",
    "cache_paused": "缓存已暂停（已应用 {0}/{1} 帧）",
    "cache_completed": "缓存播放完成，已停在最后一帧",
    "cache_stopped": "播放已停止，可再次回放",
    "cache_local_playback": "缓存回放中：Unreal 按捕获帧率本地播放 {0}/{1}",
    "cache_loop": "缓存循环播放（第 {2} 轮） {0}/{1}",
    "cache_seek": "已定位到源帧 {3}，缓存已暂停",
    "cache_paused_at": "缓存已暂停于源帧 {3}（已应用 {0}/{1} 帧）",
    "cache_segment_done": "播放段完成（源帧 {4}–{5}），已停在最后一帧",
    "cache_resumed_realtime": "{0}（已恢复实时预览）",
    "duplicates_missing": "重名骨骼已不存在，请重新设置角色",
    "duplicates_selected": "已选中 {0} 个重名骨骼",
    "replace_role": "改用 {0} 并连接",
    "replace_role_question": "原角色不可用：{0}\n改用所选角色：{1}\n即使连接失败，也会保存新角色。",
    "role_restored": "原角色已恢复，请核对后重新连接。",
    "missing_role": "原角色不可用 · {0}",
    "role_captured": "角色已设置，可以连接",
    "duplicate_bones_found": "（检测到 {0} 个重名骨骼，将由 UE 尝试映射）",
    "display_source_set": "服装名称来源已设置",
    "display_changing": "正在更换 Display 控制器，请重新连接",
    "display_captured": "Display 控制器已设置，可以连接",
    "outfit_changed": "当前衣服已切换。",
    "inputs_updated": "角色输入已更新。",
    "display_updated": "角色显示信息已更新。",
    "input_changed_connect": "连接输入已变更，请重新连接",
    "reconnecting_peer": "正在重新连接 Unreal…",
    "model_single_character": "模型工作流只支持单个角色。",
    "model_remove_secondary": "切换到动画工作流，或在连接页选择“只看主角色”后再连接。",
    "connecting_peer": "正在连接 Unreal…",
    "disconnected_status": "已断开连接",
    "diagnostic_state": "状态：{0}",
    "none": "无",
    "no_character": "未设置角色",
    "switch_sequence": "退出缓存并开始联动",
    "switch_cancel": "取消联动请求",
    "switch_before": "退出后将放弃暂停位置和循环，由 Maya 时间轴控制 UE 序列。",
    "switch_checking": "正在检查序列、角色和帧率。取消可保留缓存位置。",
    "switch_accepted": "已请求退出缓存。取消后不会开始联动，若已开始清除，成功后返回实时，否则保留缓存。",
    "switch_clearing": "正在退出缓存，等待 UE 确认。取消联动将返回实时预览。",
    "switch_changed": "条件已变，未开始联动，保留缓存。请重新检查序列、角色和帧率。",
    "switch_timeout": "UE 预检超时，仍保留缓存。可重新尝试。",
    "switch_cancelled": "已取消联动请求，保留缓存。",
    "switch_realtime": "未开始联动，已返回实时预览。",
    "switch_cancel_pending": "已取消联动，等待 UE 确认退出缓存。",
    "sequence_starting": "正在等待 UE 开始跟随…",
    "sequence_stopping": "正在等待 UE 停止跟随…",
    "sequence_wait": "正在等待 UE 确认，请稍候。",
    "sequence_already_active": "UE 已在跟随 Maya 时间轴。",
    "sequence_requires_scene": "请先在 UE 打开要跟随的关卡序列。",
    "sequence_inactive": "当前未联动",
    "sequence_cache_busy": "请返回实时预览，等待缓存清除后再开始联动。",
    "sequence_stopped": "已停止跟随，继续实时预览",
    "sequence_other_source": "场景中的相机来自另一个序列，请在 UE 中打开对应序列。",
    "camera_waiting": "正在从 UE 更新相机…",
    "camera_changed": "UE 相机有更新",
    "secondary_captured": "副对象已设置（{0} 根骨骼），连接后与主角色一起预览",
    "secondary_removed": "已移除副对象",
    "primary_continues": "已移除副对象：主角色继续预览",
    "secondary_unset_detail": "副对象骨骼：—",
    "primary_only": "只连接主角色",
    "no_display_source": "无 Display 控制器",
    "secondary_details_count": "副对象：{0} 根骨骼 · BlendShape {1} · 衣服 {2}",
    "secondary_details": "副对象：{0}",
    "secondary_removal_pending": "正在移除副对象，等待 Unreal 确认",
    "objects_connected": "已连接：主角色和副对象一起预览",
    "objects_remove_keep_primary": "移除副对象后主角色继续预览，不需要重新连接。",
    "objects_connecting": "正在连接主角色和副对象…",
    "objects_model_limit": "副对象已保存，未参与。模型工作流只支持单个角色，切回动画后可重新加入。",
    "secondary_invalid": "副对象不可用。请恢复后重新加入，或选择“只看主角色”保留预设。",
    "secondary_inactive": "副对象已保存，未参与。加入时会重新核对 UE 配对。",
    "secondary_cached": "副对象已保存，缓存只预览主角色。退出缓存后可重新加入。",
    "secondary_join_help": "请在动画工作流下结束联动或退出缓存，再加入副对象。",
    "secondary_join": "下次连接时加入",
    "secondary_rejoin": "加入并重连",
    "secondary_clear": "清除预设",
    "secondary_only": "只看主角色",
    "secondary_stop": "停止联动，只看主角色",
    "secondary_setup": "断开并设置副对象",
    "secondary_preset": "保存副对象预设",
    "secondary_pending_connect": "连接后与主角色一起预览。请在 UE 细节面板分别配对主角色和副对象。",
    "secondary_wait": "请等待当前操作完成，或先返回实时预览。",
    "set_details": "对象集合：",
    "configured": "已设置",
    "not_configured": "未设置",
    "set_revision_details": "连接中的对象：{0} · set：{1}",
    "last_secondary_removal": "上次移除：{0}",
    "realtime_preview": "实时预览",
    "cached_playback": "缓存播放",
    # Panel labels and prompts
    "connect": "连接",
    "preview": "预览",
    "camera": "相机",
    "diagnostics": "诊断",
    "animation": "动画",
    "model": "模型",
    "workflow": "工作流",
    "character": "角色",
    "set_role": "设置角色",
    "bones": "骨骼",
    "outfit_meshes": "服装网格",
    "choose_display": "选择 Display 控制器",
    "select_duplicates": "选中重名骨骼",
    "pass_bs": "传递 BS",
    "secondary": "副对象",
    "secondary_empty": "未设置 · 选中道具或第二个角色的根骨骼",
    "set_secondary": "设为副对象",
    "remove_secondary": "移除副对象",
    "realtime": "实时",
    "mode": "模式",
    "playback_cap": "传输上限",
    "cache": "缓存",
    "playback_range": "播放范围",
    "custom_range": "自定义",
    "capture_range": "捕获范围",
    "start_frame": "开始帧",
    "end_frame": "结束帧",
    "frame": "帧",
    "until": "至",
    "capture_upload": "捕获并上传",
    "upload_retained": "重传上次捕获",
    "cache_cancelling": "正在取消捕获并恢复原帧…",
    "cancel_upload": "取消上传并返回实时",
    "cache_waiting_clear": "等待 UE 清除旧缓存后再捕获 {0}/{1} 帧…",
    "cache_retained": "重传不会包含后续编辑。要查看新动作，请重新捕获。",
    "range_reversed": "结束帧不能早于开始帧",
    "cancel_capture": "取消捕获",
    "cache_in_unreal": "缓存的播放、暂停、定位和循环在 UE 的 MtoU 面板中控制。切回“实时”会清除 UE 中的缓存。",
    "ue_camera": "UE 相机",
    "update_camera": "更新相机",
    "camera_update_help": "从 UE 获取当前序列的相机，原地更新或首次导入。",
    "import_camera": "从文件导入相机…",
    "camera_import_operation": "导入相机",
    "choose_camera_manifest": "选择相机包描述文件…",
    "choose_camera_folder": "选择相机包目录…",
    "camera_manifest_filter": "相机包描述文件 (shot_package.json *.json)",
    "camera_imported": "已导入「{0}」",
    "camera_import_frame_rate": "场景帧率 {0} → {1} 帧/秒",
    "camera_import_resolution": "渲染分辨率 {0} × {1} → {2} × {3}",
    "apply_camera_update": "应用设置并更新相机",
    "camera_preview": "「{0}」导入后将使用以下设置",
    "camera_settings_unchanged": "帧率和画幅保持不变。",
    "camera_pixel_aspect": "像素宽高比 {0:g} → {1:g}",
    "camera_redo_warning": "当前有重做记录。更新相机会清除重做记录，即使写入失败也可能无法恢复。",
    "camera_history_cleared": "撤销和重做记录已清空，无法恢复。",
    "camera_redo_cleared": "原有重做记录已清空，无法恢复。",
    "camera_scene_question": "包内附带场景。导入场景会替换上次导入的模型，清空撤销和重做记录，即使导入失败也无法恢复。",
    "camera_scene_only": "仅更新相机，保留现有布景",
    "camera_scene_apply": "更新相机并导入场景",
    "camera_scene_skipped": "仅更新了相机，布景未更新。",
    "camera_scene_replaced": "已替换上一次导入的附带场景。",
    "camera_scene_visibility": "导入场景显隐",
    "hide_imported_scene": "隐藏导入场景",
    "show_imported_scene": "显示导入场景",
    "remove_imported_scene": "移除导入场景",
    "remove_imported_scene_question": "移除相机包附带的场景模型和显示层？已导入的相机将保留。",
    "camera_scene_removed": "已移除导入场景（{0} 个节点）。",
    "camera_list_separator": "、",
    "camera_retained_shots": "保留了本次相机包中没有的镜头：{0}",
    "camera_checkpoint_error": "最大画框偏差 {0} · 第 {1} 帧 · {2}",
    "camera_checkpoint_unprojectable": "检查点无法投影",
    "camera_checkpoint_shot": "{0}（{1}）",
    "camera_checkpoint_warning": "画框偏差超过 {0:g} px，相机已导入。",
    "camera_approximations": "画面近似项：{0}",
    "master_camera": "总相机",
    "shot_camera": "单镜头相机",
    "camera_strip_segment": "{0} · 第 {1}–{2} 帧",
    "sequence_follow": "Sequence 联动",
    "sequence_name": "序列",
    "level": "关卡",
    "sublevels": "子关卡",
    "time": "时间",
    "stand_in": "替换角色",
    "start_sequence": "开始联动",
    "return_realtime": "返回实时",
    "stop_sequence": "结束联动",
    "latest_operation": "最近一次操作",
    "performance": "性能",
    "maya_sample": "Maya 采样",
    "ue_apply": "UE 应用",
    "metric_help": "发送是最近一秒成功发出的帧数。跳过是被更新的待发送帧替换的累计帧数。",
    "previous_difference": "此前的连接差异",
    "full_diagnostics": "完整诊断",
    "popup_on_error": "出错时弹窗提示",
    "popup_help": "控制连接警告、连接失败及意外断开的提示；结果始终记入诊断。",
    "about": "关于",
    "connecting": "正在连接",
    "connected": "已连接",
    "reconnecting": "正在重新连接",
    "interrupted": "连接已中断",
    "maya_controls_time": "Maya 控制时间",
    "ue_playback": "UE 播放",
    "current_frame": "帧 {0:g}",
    "disconnect": "断开",
    "reset_role": "重设",
    "root_unselected": "选中一个变形根骨骼即可连接",
    "select_duplicate_count": "选中重名骨骼（{0}）",
    "bs_explanation": "用当前服装的 BlendShape 驱动 UE 中的同名表情",
    "bs_disabled": "已关闭传递 BS，仅看骨骼，不能用于模型验收。",
    "bs_no_curves": "当前服装没有表情曲线，正常使用骨骼驱动。",
    "bs_primary": "主角色",
    "bs_affected": "{0} · {1}",
    "bs_partial": "表情未完全匹配，请在「完整诊断」核对未参与的名称。",
    "close_disconnect": "关闭 Maya 工具会断开连接并释放临时资源。",
    "bs_always": "动画工作流始终传递 BlendShape",
    "custom_range_help": "选择“自定义”以编辑帧范围。",
    "frames_count": "共 {0:,} 帧",
    "cache_empty": "尚未捕获",
    "camera_list_empty": "当前场景尚未导入相机包",
    "last_camera_import": "上次导入 {0}",
    "camera_range": "{0} 台相机 · 第 {1}–{2} 帧 · {3:g} 帧/秒",
    "camera_ue_follows": "Maya 控制时间 · UE 跟随",
    "no_connection_difference": "暂无连接差异",
    "quick_performance": "发送 {0} · 跳过 {1} · UE 编辑器 {2}\n每帧预算 {3}",
    "frame_unit": " 帧",
    "choose_outfit_attribute": "选择服装属性",
    "multiple_outfit_attributes": "找到多个候选属性，请选择：",
    "connection_warning": "MtoU 连接警告",
    "connection_problem": "MtoU 连接问题",
    "view_full_diagnostics": "查看完整诊断",
    "ok": "确定",
    "cancel": "取消",
    "close": "关闭",

    # Diagnostic window and operation titles
    "set_display": "设置 Display 控制器",
    "restore_preferences": "恢复场景偏好",
    "save_preferences": "保存场景偏好",
    "reconnect": "重新连接",
    "enter_cached": "切换到缓存播放",
    "cache_operation": "缓存操作",
    "set_secondary_operation": "设置副对象",
    "result_failed": "失败",
    "result_warning": "有提示",
    "result_success": "成功",
    "no_operation_result": "暂无操作结果",
    "result_solution": "处理：{0}",
    "connection_versions": "Maya {0} · 插件 {1} · 协议 {2}\nUE {3} · 插件 {4} · 协议 {5}",
    "detailed_performance": "Maya 采样 {0} · 发送 {1} · 跳过 {2}\nUE 应用 {3} · 编辑器 {4}",
    "full_diagnostics_title": "MtoU 完整诊断",
    "details_update_time": "随最新结果刷新 · {0}",
    "recent_operation_card": "<table width=\"100%\" cellspacing=\"0\" cellpadding=\"10\" bgcolor=\"{0}\"><tr><td><span style=\"color:{1}\"><b>[最近一次操作] {2}</b></span>{3}</td></tr></table>",
    "diagnostic_character": "{0:,} 骨骼 · {1:,} BlendShape · {2} · {3}",
    "sampling_details": "采样明细",

    # Diagnostic summaries and read-back
    "realtime_performance_title": "实时预览性能：",
    "realtime_sent_frequency": "实际发送频率：{0} 帧/秒（最近 1 秒）",
    "realtime_delivery": "成功发送：{0} 帧 · 被新帧替换：{1} 帧",
    "realtime_stage": "{0}：{1:.2f} ms（最近一次执行） / {2:.2f} ms（平均）",
    "cache_summary": "上次捕获  {0}–{1} · {2:,} 帧 · {3:g} fps\n捕获于 {4}",
    "peer_value_unknown": "未知（对端未提供）",
    "version_line": "{0} · 插件 {1}，协议 {2}",
    "maya_side": "Maya 端",
    "ue_side": "UE 端",
    "peer_error": "Unreal 报告了一个错误。",

    "connection_difference_details": "仅 Maya 有：{0}\n仅 Unreal 有：{1}\n骨骼名称映射：{2}",
    "blendshape_difference_count": "BlendShape 差异 · 仅 Maya {0} 个 · 仅 UE {1} 个",
    "bone_remap_count": "骨骼名称映射 {0} 处",

    # Connection reasons
    "secondary_warning_prefix": "副对象 · ",
    "secondary_reason_prefix": "副对象：",
    "secondary_remove_requires_connection": "移除副对象需要已连接的 Unreal 会话。",
    "secondary_not_in_session": "当前对象集合中没有副对象。",
    "secondary_description_changed": "副对象的描述在本次连接中发生了变化。",
    "resolved_bind_conflicts": "（已按绑定姿势解析 {0} 处蒙皮绑定矩阵冲突）",

    # Time-control refusals
    "mode_connection_closed": "连接已结束，无法切换预览模式。",
    "cache_connection_held": "缓存播放仍在使用该连接。",
    "cache_clear_unconfirmed": "Unreal 尚未确认清除缓存。",
    "cache_sequence_conflict": "Sequence 联动期间无法进入缓存播放。",
    "cache_already_entered": "缓存播放进行中，无法再次进入。",

}


def text(key):
    return TEXT[key]
