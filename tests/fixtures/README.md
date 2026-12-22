# Происхождение данных

`proc-self-stat` снят с `/proc/self/stat` на машине сборки Arch Linux. Фикстуры i915, Xe, AMDGPU и Nouveau содержат искусственные поля с единицами и ключами из спецификации DRM fdinfo. Они проверяют общие правила разбора. Аппаратные испытания на этих GPU требуют отдельных прогонов. [Спецификация DRM fdinfo](https://docs.kernel.org/gpu/drm-usage-stats.html)
