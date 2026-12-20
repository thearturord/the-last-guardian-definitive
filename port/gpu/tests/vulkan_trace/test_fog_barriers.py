# SPDX-License-Identifier: GPL-2.0-or-later
import json
import unittest
from fog_barriers import COMPUTE, GRAPHICS, inspect, sources, submitted


class FogBarriers(unittest.TestCase):
    def test_submit_order(self):
        lines = []

        def append(name, **args):
            f = dict(name='vk' + name, args=args, sub_index=71)
            f['return'] = 'VK_SUCCESS'
            lines.append(json.dumps(dict(function=f), separators=(',', ':')).encode())

        for view in (1, 2):
            append('CreateImageView', pView=view, pCreateInfo=dict(image=view + 10))
        append('BeginCommandBuffer', commandBuffer=8)
        bindings = [dict(descriptorType='VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER',
                         pBufferInfo=[dict(buffer=8, offset=0, range=608)]),
                    dict(descriptorType='VK_DESCRIPTOR_TYPE_STORAGE_IMAGE',
                         pImageInfo=[dict(imageView=i) for i in (1, 2)])]
        append('CmdPushDescriptorSetKHR', commandBuffer=8, pipelineBindPoint='VK_PIPELINE_BIND_POINT_COMPUTE',
               pDescriptorWrites=bindings)
        append('CmdDispatch', commandBuffer=8, groupCountX=20, groupCountY=12, groupCountZ=1)
        append('BeginCommandBuffer', commandBuffer=9)
        append('CmdBeginRendering', commandBuffer=9, pRenderingInfo=dict(pDepthAttachment=dict(imageView=2)))
        append('CmdEndRendering', commandBuffer=9)
        append('QueueSubmit', queue=5, pSubmits=[dict(pCommandBuffers=[9, 8])])
        self.assertEqual(list(submitted(lines)), [(5, 71, 'depth', (12,)), (5, 71, 'aberration', (11, 12))])
        lines.pop()
        append('QueueSubmit2', queue=5, pSubmits=[dict(pCommandBufferInfos=[dict(commandBuffer=i) for i in (9, 8)])])
        self.assertEqual(list(submitted(lines)), [(5, 71, 'depth', (12,)), (5, 71, 'aberration', (11, 12))])

    def test_waits(self):
        # Isolate all four edges. Hold the depth attachment until after the
        # volume barrier in one variant, and before it in the other.
        for last in ('volume', 'depth'):
            a, b = ('volume', (20, 10)), ('depth', (30,))
            if last == 'volume':
                a, b = b, a
            barrier = 'barrier', (GRAPHICS | COMPUTE,)
            rows = [(5, 1, *a), (5, 1, *barrier), (5, 1, *b), (5, 2, *barrier),
                    (5, 2, 'raster', (40, 30, 10)), (5, 2, *barrier),
                    (5, 2, 'aberration', (50, 40)), (5, 3, *barrier),
                    (5, 3, 'volume', (10, 20))]
            rows.extend([(5, 3, *barrier), (5, 3, 'raster', (40, 30, 20)), (5, 3, *barrier),
                         (5, 3, 'aberration', (50, 40))])
            self.assertEqual(inspect(rows)['submission_gaps']['volume'][1], 1)
            for i, why in ((3, last), (5, 'raster')):
                with self.assertRaisesRegex(ValueError, why):
                    inspect(rows[:i] + rows[i+1:])
                wrong = COMPUTE if why == 'depth' else GRAPHICS
                with self.assertRaisesRegex(ValueError, why):
                    inspect(rows[:i] + [(5, 2, 'barrier', (wrong,))] + rows[i+1:])
            with self.assertRaisesRegex(ValueError, 'history'):
                inspect(rows[:8] + [(5, 3, 'volume', (99, 20))])
            with self.assertRaisesRegex(ValueError, 'trace ends before aberration'):
                inspect(rows[:-1])
            with self.assertRaisesRegex(ValueError, 'missing aberration'):
                inspect(rows[:6] + rows[7:])
            with self.assertRaisesRegex(ValueError, 'separate queues'):
                inspect(rows[:-1] + [(6, 3, 'volume', (10, 20))])

    def test_masks(self):
        good = dict(srcStageMask='0x10000', srcAccessMask=65536, dstStageMask='0x10000', dstAccessMask='0x18000')
        self.assertEqual(sources(good), GRAPHICS | COMPUTE)
        self.assertEqual(sources({**good, 'srcStageMask': '0x8020'}), GRAPHICS)
        self.assertEqual(sources({**good, 'srcStageMask': '0x802'}), COMPUTE)
        self.assertFalse(sources({**good, 'dstStageMask': GRAPHICS}))
        self.assertFalse(sources({**good, 'dstAccessMask': 0x10000}))
        for field in good:
            self.assertFalse(sources({**good, field: 0}))


if __name__ == '__main__':
    unittest.main()
