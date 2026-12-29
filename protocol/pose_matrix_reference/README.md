# 旧版 Maya 矩阵换算对照

#49 的样本记录了 Maya 求值后的世界矩阵，以及旧发送端交给 UE 的每骨 10 个局部变换分量。
用普通 Python 运行 `check.py` 即可核对换算结果，脚本只读取固定的 JSON。
UE 的 `MtoUOptIn.Runtime.PoseMath.MayaReference` 使用
`-MtoUPoseMatrixReference=<checkout>/protocol/pose_matrix_reference/cases.json`
核对同一组换算结果。制作角色的最终显示见[逐骨与表情验收](../../docs/testing.md#full-pose-evidence)。

`cases.json` 每组都把父节点排在子节点之前。按索引确定实际父子关系，
用路径、节点类型和短名核对结构父节点和跨分支重名。

| 每骨字段 | 含义 |
| --- | --- |
| `parent` | 父节点在同组内的索引。根节点取 `-1`。 |
| `world` | 16 个双精度数，按连续四行存储，采用行向量右乘。末行前三项是以厘米为单位的平移。 |
| `legacy_ue_local` | UE 基底下的局部变换，按 `[tx, ty, tz, qx, qy, qz, qw, sx, sy, sz]` 排列。 |
| `legacy_maya_local_shear` | Maya 分解得到的剪切分量 `[XY, XZ, YZ]`，仅供对照。旧发送端舍去了这三项。 |

## 复现

样本使用 Autodesk Maya 2024.2（API 20240200）和旧版提交
`08a050d1f7065d960201de77657ff2c19d56bdc2` 生成。脚本现场创建合成层级，
调用旧版 `scene.build_hierarchy` 和 `scene.read_world_matrices` 取得实际层级与求值矩阵，
再依次调用 `scene.convert_pose_matrices` → `scene.sample_matrix` → `space.convert_transform`
取得旧版发送值。

从当前检出的根目录运行。`<LegacyCheckout>` 指向固定提交的旧版检出，
其 `maya/MtoULiveLink/scripts` 必须干净。用 `--check` 重新捕获并核对现有 JSON。
需要重新生成时去掉 `--check`，也可使用 `--output` 指定输出路径。
在单独的 PowerShell 会话中运行，每次使用新的[临时目录](../../docs/testing.md#acceptance-fixtures)。

```powershell
$env:MAYA_APP_DIR = (New-Item -ItemType Directory -ErrorAction Stop ".tmp/mtou/scratch/pose-matrix-$(New-Guid)/maya").FullName
$env:PYTHONDONTWRITEBYTECODE = '1'
& '<Maya2024>/bin/mayapy.exe' protocol/pose_matrix_reference/capture.py --legacy-root '<LegacyCheckout>' --check
python protocol/pose_matrix_reference/check.py
```

## 可复用的双精度计算

1. 根直接用世界矩阵。其它骨解 `L × W_parent = W_child`。对父线性 3×3 转置并做带部分主元的消元，
   同时求子骨前三行及 `(T_child − T_parent)`。零主元表示所需父矩阵奇异。
   样本中的转动父轴小至 `1e-12`，仍参与求逆。先减世界平移也减少了远离原点时的消去误差。
2. 在 Maya 基底按 X、Y、Z 行处理。Y 行减去它在已处理的 X 行上的投影，
   Z 行依次减去它在 X、Y 行上的投影。
   实测 Maya 2024.2 在投影绝对值 `≤ 1e-10` 时略去该投影。
   每行处理后的长度都记为尺度。只有长度 `> 1e-10` 时才归一化该行，
   否则保留原值参与后续分解。剪切量取自投影，只有接收行归一化时才除以该行长度。
3. 处理后的三行若为负手性，只翻第 3 行，把负号记在 Maya Z 尺度上，XZ 和 YZ 剪切同时反号。
   按 XYZ 欧拉分支提取朝向。当 X 行前两项的长度 `≤ 1e-5`，用 `atan2(-Z.y, Y.y)` 求 X 角，
   Z 角取零。旧版的这一分支对极小轴的朝向有可见影响，样本 `tiny_axis_near_gimbal` 覆盖了该分支。
   舍剪切后仅映射局部变换，平移和尺度交换 Y/Z，四元数映射为 `(-qx,-qz,-qy,qw)` 后归一。

这里的分解阈值来自 Maya 实测。求逆保留微小的非零主元。样本中的结构父以矩阵插头写入精确零轴，
旧版仍为其子骨发出有限的局部值，子骨 X 位置与 X 尺度均为零。新契约预期
`BIND_POSE_INVALID`，拒绝整组，定位到索引 `2` 的子骨及索引 `1` 的父骨。

## 实测最大误差

位置取三维距离，朝向取归一四元数绝对点积对应的角度。每骨门限为 `0.01 cm` / `0.05°`。
独立检查额外核对尺度的零值和符号，并以 `0.0005` 分别检查尺度相对差和剪切绝对差。
厘米、米、英寸三组来自同一个场景，修改显示单位后从 Maya 查询的位置数值按对应比例变化，
API 世界矩阵和旧发送值均逐项相等。

| 样本组 | 骨数 | 位置（cm） | 朝向（°） | 尺度绝对差 | 尺度相对差 | 剪切绝对差 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `ordinary_cm` / `ordinary_m` / `ordinary_in`（各组） | 2 | 4.26e-14 | 0 | 2.22e-16 | 2.22e-16 | 0 |
| `rotated_nonuniform_parent` | 3 | 1.05e-6 | 1.71e-6 | 1.33e-15 | 1.22e-15 | 0 |
| `shear_structural_parent_duplicate_name` | 5 | 1.89e-14 | 1.71e-6 | 6.66e-16 | 6.66e-16 | 4.44e-16 |
| `reflections_and_shear` | 11 | 2.22e-14 | 1.71e-6 | 2.22e-15 | 6.66e-16 | 7.77e-16 |
| `near_singular_rotated_parent` | 2 | 0.00048828125 | 0.00924389303 | 0.000225339 | 0.000150237 | 0.000301395 |
| `tiny_axes_with_shear` | 7 | 0 | 0.0156393133 | 3.73e-8 | 3.73e-8 | 0.000244141 |
| `tiny_axis_near_gimbal` | 1 | 0 | 0 | 4.44e-16 | 2.22e-16 | 0 |
| `singular_parent` | 3 | 拒绝整组 |  |  |  |  |
